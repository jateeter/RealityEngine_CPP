#include "reality/reality.hpp"
#include "reality/arbiter.hpp"
#include "reality/sta_checker.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace reality {

namespace {
constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Minted identity is `<prefix>-<uuid>`, a time-ordered (version 7) UUID in
// canonical lowercase form, on every runtime (RealityEngine_CI#518, #281). Ids
// are unique across the universe, recognisable by shape -- corpus ids are never
// UUIDs -- and they sort in creation order: 48 bits of Unix milliseconds, then a
// 12-bit counter that increases within one millisecond, then 62 random bits.
//
// Creation order is load-bearing. SURFACE_SPEC breaks `activeRegions` ties on
// machineId, so two machines on one region are ordered by their ids; random
// (v4) ids ordered them differently on every engine and split universal
// vectors on every event. Engines that load the same machines in the same order
// mint ids that sort the same way, as the earlier `<prefix>-<millis>-<n>` did.
std::string make_uuid() {
  static std::mt19937_64 rng{std::random_device{}()};
  static std::mutex rngMutex;
  static uint64_t lastMs = 0;
  static uint64_t counter = 0;
  uint64_t ms = 0, seq = 0, rand = 0;
  {
    std::lock_guard<std::mutex> lock(rngMutex);
    ms = static_cast<uint64_t>(now_ms());
    if (ms <= lastMs) {
      ms = lastMs;
      if (++counter > 0xFFFULL) {  // counter exhausted: borrow the next millisecond
        ++ms;
        counter = 0;
      }
    } else {
      counter = 0;
    }
    lastMs = ms;
    seq = counter;
    rand = rng();
  }
  const uint64_t hi = ((ms & 0xFFFFFFFFFFFFULL) << 16) | 0x7000ULL | seq;      // version 7
  const uint64_t lo = (rand & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;  // RFC 9562 variant
  char buf[37];
  std::snprintf(buf, sizeof buf, "%08llx-%04llx-%04llx-%04llx-%012llx",
                static_cast<unsigned long long>(hi >> 32),
                static_cast<unsigned long long>((hi >> 16) & 0xFFFFULL),
                static_cast<unsigned long long>(hi & 0xFFFFULL),
                static_cast<unsigned long long>(lo >> 48),
                static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFULL));
  return buf;
}
std::string make_id(const std::string& prefix) { return prefix + "-" + make_uuid(); }

static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

class DomainWorkerPool {
public:
  DomainWorkerPool() {
    const char* workersEnv = std::getenv("DOMAIN_WORKERS");
    const char* capacityEnv = std::getenv("DOMAIN_QUEUE_CAPACITY");
    size_t n = workersEnv ? static_cast<size_t>(std::max(1, std::atoi(workersEnv))) : static_cast<size_t>(std::max(2u, std::thread::hardware_concurrency()));
    queueCapacity = capacityEnv ? static_cast<size_t>(std::max(1, std::atoi(capacityEnv))) : n * 256;
    workers.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      workers.emplace_back([this]() { run(); });
    }
  }

  ~DomainWorkerPool() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
    }
    cv.notify_all();
    for (auto& worker : workers) if (worker.joinable()) worker.join();
  }

  template <typename Fn>
  auto submit(Fn&& fn) -> std::optional<std::future<decltype(fn())>> {
    using R = decltype(fn());
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
    auto future = task->get_future();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (jobs.size() >= queueCapacity) {
        rejected.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
      }
      jobs.push_back([task]() { (*task)(); });
    }
    cv.notify_one();
    return future;
  }

  bool try_reserve(size_t count) {
    std::lock_guard<std::mutex> lock(mutex);
    if (jobs.size() + reserved + count > queueCapacity) {
      rejected.fetch_add(count, std::memory_order_relaxed);
      return false;
    }
    reserved += count;
    return true;
  }

  void release_reservation(size_t count) {
    std::lock_guard<std::mutex> lock(mutex);
    reserved = count > reserved ? 0 : reserved - count;
  }

  template <typename Fn>
  auto submit_reserved(Fn&& fn) -> std::future<decltype(fn())> {
    using R = decltype(fn());
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
    auto future = task->get_future();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (reserved == 0) throw std::runtime_error("Domain worker reservation exhausted");
      --reserved;
      jobs.push_back([task]() { (*task)(); });
    }
    cv.notify_one();
    return future;
  }

  WorkerPoolMetrics metrics() const {
    std::lock_guard<std::mutex> lock(mutex);
    return {
      workers.size(),
      jobs.size() + reserved,
      active.load(std::memory_order_relaxed),
      completed.load(std::memory_order_relaxed),
      rejected.load(std::memory_order_relaxed),
      queueCapacity
    };
  }

private:
  void run() {
    while (true) {
      std::function<void()> job;
      {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this]() { return stopping || !jobs.empty(); });
        if (stopping && jobs.empty()) return;
        job = std::move(jobs.front());
        jobs.pop_front();
      }
      active.fetch_add(1, std::memory_order_relaxed);
      job();
      active.fetch_sub(1, std::memory_order_relaxed);
      completed.fetch_add(1, std::memory_order_relaxed);
    }
  }

  mutable std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::function<void()>> jobs;
  std::vector<std::thread> workers;
  size_t queueCapacity = 0;
  size_t reserved = 0;
  std::atomic_size_t active{0};
  std::atomic_size_t completed{0};
  std::atomic_size_t rejected{0};
  bool stopping = false;
};

static DomainWorkerPool& domain_workers() {
  static DomainWorkerPool pool;
  return pool;
}

std::string to_string(ComparatorType t) {
  switch (t) {
    case ComparatorType::Equals: return "equals";
    case ComparatorType::Threshold: return "threshold";
    case ComparatorType::Pattern: return "pattern";
    case ComparatorType::Custom: return "custom";
    case ComparatorType::Gte: return "gte";
  }
  return "gte";
}

std::string to_string(ArbiterRule r) {
  switch (r) {
    case ArbiterRule::And: return "and";
    case ArbiterRule::Or: return "or";
    case ArbiterRule::Passthrough: return "passthrough";
  }
  return "passthrough";
}

std::string to_string(SimPattern p) {
  switch (p) {
    case SimPattern::Sine: return "sine";
    case SimPattern::Sawtooth: return "sawtooth";
    case SimPattern::Square: return "square";
    case SimPattern::LinearRamp: return "linear-ramp";
    case SimPattern::RandomWalk: return "random-walk";
    case SimPattern::Constant: return "constant";
    case SimPattern::GaussianNoise: return "gaussian-noise";
    case SimPattern::Binary: return "binary";
  }
  return "constant";
}

std::string to_string(MatchAlgorithm a) {
  return a == MatchAlgorithm::Equals ? "equals" : "gte";
}

ComparatorType comparator_from_declared(const std::string& s) {
  const auto v = lower(s);
  if (v == "equals" || v == "threshold" || v == "pattern" || v == "custom" || v == "gte") return comparator_from_string(s);
  return ComparatorType::Gte;
}

std::vector<std::string> comparator_warnings(const std::string& machineName, const Json& m) {
  auto reason = [](const std::string& name) -> std::string {
    const auto v = lower(name);
    if (v == "gte" || v == "equals" || v == "threshold" || v == "pattern") return "";
    if (v == "custom") return "is not implemented; matched as equals";
    return "is unknown; matched as gte";
  };
  std::vector<std::string> out;
  if (m.at("matchAlgorithm").is_string()) {
    const std::string name = m.at("matchAlgorithm").as_string();
    const std::string r = reason(name);
    if (!r.empty()) out.push_back("comparator warning: machine " + machineName + ": matchAlgorithm \"" + name + "\" " + r);
  }
  std::set<std::string> names;
  for (const auto& sj : m.at("sequences").is_array() ? m.at("sequences").array() : Json::Array{})
    for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{})
      for (const auto& ej : vj.at("elements").is_array() ? vj.at("elements").array() : Json::Array{})
        if (ej.at("comparatorType").is_string() && !reason(ej.at("comparatorType").as_string()).empty())
          names.insert(ej.at("comparatorType").as_string());
  for (const auto& name : names)
    out.push_back("comparator warning: machine " + machineName + ": comparatorType \"" + name + "\" " + reason(name));
  return out;
}

bool binary_read(const PerceptualMapping& m) { return m.outputCellRead && *m.outputCellRead == "binary"; }

std::vector<Vector> binary_cells(const std::vector<Vector>& outputs) {
  std::vector<Vector> out = outputs;
  for (auto& v : out)
    for (auto& x : v) x = std::isnan(x) ? -1.0 : x >= 0.5 ? 1.0 : 0.0;
  return out;
}

std::optional<Vector> binary_fold(const std::vector<Vector>& outputs,
                                  OutputMergeTransformation t,
                                  std::optional<int> chainTop) {
  if (outputs.empty()) return std::nullopt;
  const auto cells = binary_cells(outputs);
  size_t width = 0;
  for (const auto& o : cells) width = std::max(width, o.size());
  Vector out;
  out.reserve(width);
  for (size_t i = 0; i < width; ++i) {
    std::vector<Vector> column;
    for (const auto& o : cells) {
      const double x = i < o.size() ? o[i] : 0.0;  // past its end a contribution reads 0
      if (x != -1.0) column.push_back(Vector{x});
    }
    if (column.empty()) { out.push_back(0.0); continue; }  // -1 is in no alphabet: nothing asserts the cell
    auto folded = fold_outputs(column, t, chainTop, nullptr);
    if (!folded) return std::nullopt;  // a strong fold with no chain top
    out.push_back((*folded)[0]);
  }
  return out;
}

ComparatorType comparator_from_string(const std::string& s) {
  const auto v = lower(s);
  if (v == "equals") return ComparatorType::Equals;
  if (v == "threshold") return ComparatorType::Threshold;
  if (v == "pattern") return ComparatorType::Pattern;
  if (v == "custom") return ComparatorType::Custom;
  if (v == "gte") return ComparatorType::Gte;
  throw std::invalid_argument("Unknown comparator type: " + s);
}

std::string to_string(OutputMergeTransformation t) {
  switch (t) {
    case OutputMergeTransformation::Or:   return "or";
    case OutputMergeTransformation::And:  return "and";
    case OutputMergeTransformation::Xor:  return "xor";
    case OutputMergeTransformation::Nor:  return "nor";
    case OutputMergeTransformation::Nand: return "nand";
    case OutputMergeTransformation::Meet:              return "meet";
    case OutputMergeTransformation::Join:              return "join";
    case OutputMergeTransformation::StrongConjunction: return "strong-conjunction";
    case OutputMergeTransformation::StrongDisjunction: return "strong-disjunction";
    case OutputMergeTransformation::DiscreteMedian:    return "discrete-median";
  }
  return "or";
}
OutputMergeTransformation output_merge_from_string(const std::string& s) {
  const auto v = lower(s);
  if (v == "or")   return OutputMergeTransformation::Or;
  if (v == "and")  return OutputMergeTransformation::And;
  if (v == "xor")  return OutputMergeTransformation::Xor;
  if (v == "nor")  return OutputMergeTransformation::Nor;
  if (v == "nand") return OutputMergeTransformation::Nand;
  if (v == "meet")               return OutputMergeTransformation::Meet;
  if (v == "join")               return OutputMergeTransformation::Join;
  if (v == "strong-conjunction") return OutputMergeTransformation::StrongConjunction;
  if (v == "strong-disjunction") return OutputMergeTransformation::StrongDisjunction;
  if (v == "discrete-median")    return OutputMergeTransformation::DiscreteMedian;
  throw std::invalid_argument("Unknown output merge transformation: " + s);
}

namespace {

// Saturation ceiling for a single contributed cell. The multi-valued folds sum
// over the collection in a 64-bit accumulator; clamping each term here means no
// corpus, however malformed, can overflow it. A machine would need more than
// 2^23 simultaneous potential outputs to reach the bound even at the ceiling,
// and `pendingOutputs` is bounded by the machine's completed Reality Events.
constexpr long long kMvValueCeiling = 1LL << 40;

// Read cell `i` of a contribution as a chain member.
//
// Engine cells are double; chain members are conceptually non-negative
// integers. The conversion is spelled out rather than left to a cast because a
// cast truncates, and truncation makes the fold a function of floating-point
// representation error: an arbiter-scaled 2.9999999996 would fold as 2 on one
// runtime and 3 on another that accumulated the scaling differently. llround is
// used rather than rint/nearbyint because those honour the dynamic rounding
// mode, which is process state the fold must not depend on.
//
// Beyond the end of a short contribution the value is 0 — the same implicit-zero
// rule the Boolean path uses. Negatives and NaN floor at the chain bottom; the
// `!(x > 0.0)` form catches NaN, which every ordered comparison would let
// through.
//
// With the machine's output alphabet the member is the nearest letter of that
// chain instead, a tie going to the larger (FOLD_PLACEMENT.md, Machines#503):
// IFRS declares {0, 0.5, 1}, and reading its 0.5 as the integer 1 presented a
// value the machine never asserted. An integer alphabet gives the same member
// as the integer rule. Members are doubles: integers up to the 2^40 ceiling
// are exact in a double, and so are their sums for any realistic n.
inline double mv_value(const Vector& v, size_t i, const std::vector<double>* alphabet) {
  if (i >= v.size()) return 0;
  const double x = v[i];
  if (!(x > 0.0)) return 0;
  if (alphabet && !alphabet->empty()) {
    double best = alphabet->front();
    for (double a : *alphabet)
      if (std::abs(a - x) <= std::abs(best - x)) best = a;
    return best;
  }
  const long long n = std::llround(x);
  return static_cast<double>(n < kMvValueCeiling ? n : kMvValueCeiling);
}

}  // namespace

std::optional<Vector> fold_outputs(const std::vector<Vector>& outputs,
                                   OutputMergeTransformation t,
                                   std::optional<int> chainTop,
                                   const std::vector<double>* alphabet) {
  // No completed Reality Event means no output. A machine that presents nothing
  // is not the same as one presenting zeros, and collapsing the two would have
  // the PE clear a region no machine wrote.
  if (outputs.empty()) return std::nullopt;

  // Widest contributor wins the width; shorter ones contribute 0 beyond their
  // end. Every potential output of one machine comes from the same output
  // region, so they agree in practice — this only keeps a malformed corpus from
  // truncating a peer's contribution silently.
  size_t width = 0;
  for (const auto& o : outputs) width = std::max(width, o.size());

  // Bitwise over {0,1}: the corpus declares binary output vectors and the
  // transformations are logical. `!= 0.0` rather than `== 1.0` so a value the
  // arbiter scaled still reads as asserted.
  auto bit = [](const Vector& v, size_t i) { return i < v.size() && v[i] != 0.0; };

  // An n-input gate, not a chain of two-input ones. The collection carries no
  // order, so the transformation is applied to the whole of it at once and its
  // truth table is a function of `k` — how many contributions assert this cell
  // — and `n`, how many there are.
  //
  // Chaining two-input gates would not be equivalent: NOR and NAND are
  // commutative but not associative, so a pairwise fold of them depends on
  // ordering. That is a property of the chained circuit, not of the n-input
  // gate, and it is the reason this is written over counts.
  //
  // CONTESTED — not settled, do not build on it. It has been asserted that any
  // transformation added later must likewise be a function of k and n alone,
  // i.e. symmetric in its inputs, on the grounds that anything else could
  // evolve differently on runtimes that enumerate a machine's outputs in
  // different orders. That generalisation is disputed. What is established is
  // narrower and sufficient here: these five gates are each symmetric, verified
  // by exhaustion in RealityEngine_Machines
  // tests/contracts/owl_semantics_test.py. A future transformation should be
  // judged on its own terms until the general rule is settled.
  const size_t n = outputs.size();
  Vector out(width, 0.0);

  switch (t) {
    case OutputMergeTransformation::Or:
    case OutputMergeTransformation::And:
    case OutputMergeTransformation::Xor:
    case OutputMergeTransformation::Nor:
    case OutputMergeTransformation::Nand:
      for (size_t i = 0; i < width; ++i) {
        size_t k = 0;
        for (const auto& o : outputs) if (bit(o, i)) ++k;
        bool asserted = false;
        switch (t) {
          case OutputMergeTransformation::Or:   asserted = k >= 1;      break;
          case OutputMergeTransformation::And:  asserted = k == n;      break;
          case OutputMergeTransformation::Xor:  asserted = (k % 2) == 1; break;
          case OutputMergeTransformation::Nor:  asserted = k == 0;      break;
          case OutputMergeTransformation::Nand: asserted = k < n;       break;
          default: break;  // unreachable; the outer switch already selected
        }
        out[i] = asserted ? 1.0 : 0.0;
      }
      return out;
    default:
      break;
  }

  // ── multi-valued fold over the chain {0..k} ────────────────────────────────
  //
  // Same n-input, order-free contract as the Boolean path above: each of these
  // is symmetric, so the collection's enumeration order — which differs between
  // runtimes — cannot reach the result. Verified by exhaustion against
  // RealityEngine_CI/scripts/experiment-mv-transforms.py.
  //
  // Everything loop-invariant is computed here rather than per cell, and each
  // transform below is a single pass over the collection with its early exit
  // written into the loop condition. Complexity is stated per transform; all
  // are O(width · n) overall with no allocation inside the cell loop.
  //
  // `bit()` is deliberately not used: these read magnitudes, not assertions.
  // ⊕ and ⊙ are undefined without a chain top and refuse rather than guess one;
  // see kRefuseChainFoldWithoutTop. Checked before any work so the refusal
  // costs nothing in the hot path.
  if (kRefuseChainFoldWithoutTop && !chainTop.has_value() &&
      (t == OutputMergeTransformation::StrongConjunction ||
       t == OutputMergeTransformation::StrongDisjunction)) {
    return std::nullopt;
  }
  // Meet and DiscreteMedian never read k. Join reads it only as an early-exit
  // bound and is total without one, so an unbounded sentinel is safe for it.
  const double k = chainTop.value_or(0);
  const bool bounded = chainTop.has_value();

  // Loop-invariants hoisted out of the cell loop. The strong-conjunction
  // threshold k(n−1) depends only on the collection size, and the median's
  // selection index only on n — recomputing either per cell would be width
  // times more arithmetic for the same answer.
  const double conjunctionThreshold = k * (static_cast<double>(n) - 1);
  const size_t medianIndex = (n - 1) / 2;

  // The median's scratch buffer, allocated once for the whole fold and refilled
  // per cell. std::nth_element permutes what it selects over, so it needs a
  // mutable copy; taking that copy inside the cell loop would put an allocation
  // in the hot path of every cell of every machine of every step.
  std::vector<double> scratch;
  if (t == OutputMergeTransformation::DiscreteMedian) scratch.resize(n);

  switch (t) {
    // meet — min. O(n) per cell, single pass, early exit at the chain bottom,
    // which absorbs: no later contribution can lift a 0.
    case OutputMergeTransformation::Meet:
      for (size_t i = 0; i < width; ++i) {
        double acc = mv_value(outputs[0], i, alphabet);
        for (size_t j = 1; j < n && acc > 0; ++j) {
          const double v = mv_value(outputs[j], i, alphabet);
          if (v < acc) acc = v;
        }
        out[i] = acc;
      }
      break;

    // join — max. O(n) per cell, single pass. The early exit needs a declared
    // chain top; without one join is still total, it just runs to the end. The
    // `bounded` test sits behind the improvement test so it costs nothing on
    // the cells that never rise.
    case OutputMergeTransformation::Join:
      // Each read is CLAMPED to k when k is known, and the clamp is
      // load-bearing rather than cosmetic. Without it the early exit makes join
      // order-dependent for a contribution above the chain: an earlier
      // out-of-chain value stops the scan at its own magnitude and a later one
      // is never compared, so [1,3,5] at k=3 answered 3 while [5,3,1] answered
      // 5 — the same collection, two results, which is precisely the property
      // this fold exists to guarantee. The on-chain sweep cannot see it, since
      // there the early exit can only fire on a genuine maximum.
      //
      // A contribution above k is a malformed corpus; reading it as k neither
      // fabricates a rung nor lets arrival order decide (RealityEngine_CI#158).
      for (size_t i = 0; i < width; ++i) {
        double acc = mv_value(outputs[0], i, alphabet);
        if (bounded && acc > k) acc = k;
        for (size_t j = 1; j < n; ++j) {
          double v = mv_value(outputs[j], i, alphabet);
          if (bounded && v > k) v = k;
          if (v > acc) {
            acc = v;
            if (bounded && acc >= k) break;
          }
        }
        out[i] = acc;
      }
      break;

    // strong-conjunction ⊙ — max(0, Σx − k(n−1)). O(n) per cell, single pass
    // sum. No early exit is available and none is missing: every term is
    // non-negative and only raises the sum, so no prefix can decide the result
    // before the last contribution is read.
    case OutputMergeTransformation::StrongConjunction:
      for (size_t i = 0; i < width; ++i) {
        double total = 0;
        for (size_t j = 0; j < n; ++j) total += mv_value(outputs[j], i, alphabet);
        out[i] = total > conjunctionThreshold ? total - conjunctionThreshold : 0;
      }
      break;

    // strong-disjunction ⊕ — min(k, Σx). O(n) per cell, single pass sum with an
    // early exit once k is reached: the sum saturates there and the remaining
    // contributions cannot move it back down.
    case OutputMergeTransformation::StrongDisjunction:
      for (size_t i = 0; i < width; ++i) {
        double total = 0;
        for (size_t j = 0; j < n; ++j) {
          total += mv_value(outputs[j], i, alphabet);
          if (total >= k) { total = k; break; }
        }
        out[i] = total;
      }
      break;

    // discrete-median — O(n) selection per cell via nth_element, not an
    // O(n log n) sort: only the middle element is needed, so ordering the rest
    // is work thrown away.
    //
    // For even n this is floor(median), which over integers is exactly the
    // lower of the two middle elements — so the step is a selection and never a
    // division. That is a determinism property as much as an efficiency one: an
    // integer selection cannot differ across runtimes the way a float division
    // rounding at the last bit could.
    case OutputMergeTransformation::DiscreteMedian:
      for (size_t i = 0; i < width; ++i) {
        for (size_t j = 0; j < n; ++j) scratch[j] = mv_value(outputs[j], i, alphabet);
        const auto mid = scratch.begin() + static_cast<std::ptrdiff_t>(medianIndex);
        std::nth_element(scratch.begin(), mid, scratch.end());
        out[i] = scratch[medianIndex];
      }
      break;

    default:
      break;  // unreachable; the Boolean gates returned above
  }
  return out;
}
ArbiterRule arbiter_from_string(const std::string& s) {
  const auto v = lower(s);
  if (v == "and") return ArbiterRule::And;
  if (v == "or") return ArbiterRule::Or;
  if (v == "passthrough") return ArbiterRule::Passthrough;
  throw std::invalid_argument("Unknown arbiter rule: " + s);
}

SimPattern sim_pattern_from_string(const std::string& s) {
  if (s == "sine") return SimPattern::Sine;
  if (s == "sawtooth") return SimPattern::Sawtooth;
  if (s == "square") return SimPattern::Square;
  if (s == "linear-ramp") return SimPattern::LinearRamp;
  if (s == "random-walk") return SimPattern::RandomWalk;
  if (s == "constant") return SimPattern::Constant;
  if (s == "gaussian-noise") return SimPattern::GaussianNoise;
  if (s == "binary") return SimPattern::Binary;
  throw std::invalid_argument("Unknown sim pattern: " + s);
}

MatchAlgorithm match_algorithm_from_string(const std::string& s) {
  if (s == "equals") return MatchAlgorithm::Equals;
  if (s == "gte") return MatchAlgorithm::Gte;
  throw std::invalid_argument("Unknown match algorithm: " + s);
}

RealityEvent::RealityEvent(std::vector<VectorElement> elems, bool initial, std::string vectorId)
  : id(std::move(vectorId)), elements(std::move(elems)), isInitial(initial),
    state(initial ? VectorState::Active : VectorState::Inactive) {}

bool RealityEvent::is_active() const { return state == VectorState::Active; }
void RealityEvent::set_active(const std::vector<std::string>& predecessor) {
  state = VectorState::Active;
  predecessorChain = predecessor;
}
void RealityEvent::clear_active() {
  if (!isInitial) {
    state = VectorState::Inactive;
    predecessorChain.clear();
  }
}
std::vector<std::string> RealityEvent::provenance_chain() const {
  std::vector<std::string> chain = predecessorChain;
  chain.push_back(id);
  return chain;
}
bool RealityEvent::was_just_matched() const { return justMatched; }
void RealityEvent::set_was_just_matched() { justMatched = true; }
void RealityEvent::clear_was_just_matched() { justMatched = false; }
void RealityEvent::add_next_vector(const std::string& vectorId) {
  if (std::find(nextVectorIds.begin(), nextVectorIds.end(), vectorId) == nextVectorIds.end()) nextVectorIds.push_back(vectorId);
}
void RealityEvent::add_output_vector(OutputVector ov) { outputVectors.push_back(std::move(ov)); }
const std::vector<std::string>& RealityEvent::next_vector_ids() const { return nextVectorIds; }
const std::vector<OutputVector>& RealityEvent::output_vectors() const { return outputVectors; }

MatchResult RealityEvent::match(const Vector& input, std::optional<ComparatorType> overrideType) const {
  if (input.size() != elements.size()) {
    MatchResult r;
    r.metadata["error"] = "Vector dimension mismatch";
    return r;
  }
  double total = 0.0;
  for (size_t i = 0; i < elements.size(); ++i) {
    const auto& elem = elements[i];
    double in = input[i];
    if (elem.dontCare) {
      // Decided before any comparator: the element's, the machine's
      // matchAlgorithm and an override all do not apply. The graded score is
      // outside the match contract; a don't care counts as a full match.
      total += 1.0;
      continue;
    }
    ComparatorType type = overrideType.value_or(elem.comparatorType.value_or(matchAlgorithm));
    double score = 0.0;
    bool ok = false;
    switch (type) {
      case ComparatorType::Equals:
      case ComparatorType::Custom:
        ok = elem.value == in;
        score = ok ? 1.0 : 0.0;
        break;
      case ComparatorType::Threshold: {
        double t = elem.threshold.value_or(0.1);
        double diff = std::abs(elem.value - in);
        ok = diff <= t;
        score = ok && t != 0.0 ? 1.0 - diff / t : (ok ? 1.0 : 0.0);
        break;
      }
      case ComparatorType::Pattern: {
        score = 1.0 - std::abs(elem.value - in);
        ok = score >= elem.threshold.value_or(0.5);
        break;
      }
      case ComparatorType::Gte: {
        double t = elem.threshold.value_or(0.5);
        bool inputHigh = in >= t;
        bool valueHigh = elem.value >= t;
        ok = inputHigh == valueHigh;
        if (ok) {
          score = inputHigh
            ? (t < 1.0 ? (in - t) / (1.0 - t) : 1.0)
            : (t > 0.0 ? (t - in) / t : 1.0);
          score = std::clamp(score, 0.0, 1.0);
        }
        break;
      }
    }
    if (!ok) {
      MatchResult r;
      r.score = elements.empty() ? 0.0 : total / static_cast<double>(elements.size());
      r.metadata["failedAtIndex"] = static_cast<double>(i);
      return r;
    }
    total += score;
  }
  return MatchResult{true, elements.empty() ? 0.0 : total / static_cast<double>(elements.size()), {}};
}

RealityEvent::Transition RealityEvent::transition(const Vector& input, std::optional<ComparatorType> overrideType) {
  auto mr = match(input, overrideType);
  if (!mr.matched) {
    if (!isInitial) clear_active();
    return {false, {}, {}, mr, {}};
  }
  // Stamp every emitted output with the full evidence chain that led here
  // (predecessor chain + this.id).  Listeners read this off the
  // mergeBatch payload as the audit trail behind the assertion.
  std::vector<std::string> chain = provenance_chain();
  std::vector<OutputVector> stamped = outputVectors;
  for (auto& o : stamped) o.provenance = chain;

  // A matched event keeps nothing, final or not: the next Active set is the
  // initial events plus every follower of every matched event, its own
  // self-loop included (RealityEngine_CI#1028, MACHINE_CONCEPT §1). The
  // sequence re-activates followers after every active event was tried.
  clear_active();
  return {true, nextVectorIds, std::move(stamped), mr, std::move(chain)};
}

Json RealityEvent::to_json() const {
  Json::Array elems;
  for (const auto& e : elements) {
    Json::Object o{{"value", e.value}};
    if (e.comparatorType) o["comparatorType"] = to_string(*e.comparatorType);
    if (e.threshold) o["threshold"] = *e.threshold;
    elems.emplace_back(o);
  }
  Json::Array next;
  for (const auto& n : nextVectorIds) next.emplace_back(n);
  Json::Array outs;
  for (const auto& o : outputVectors) outs.push_back(reality::to_json(o));
  return Json::Object{
    {"id", id}, {"matchAlgorithm", to_string(matchAlgorithm)}, {"elements", elems},
    {"state", is_active() ? "active" : "inactive"}, {"isActive", is_active()},
    {"nextEventIds", next}, {"outputEvents", outs}, {"isInitial", isInitial},
    {"wasJustMatched", justMatched}, {"metadata", metadata}
  };
}

CriticalEventSequence::CriticalEventSequence(std::string sequenceName, std::string sequenceId)
  : id(std::move(sequenceId)), name(std::move(sequenceName)) {}

long CriticalEventSequence::days_since_deprecation() const {
  if (deprecatedAt.empty()) return 0;
  // Accept "YYYY-MM-DD" and "YYYY-MM-DDTHH:MM:SSZ".  Anything more exotic
  // returns 0 — same conservative fallback as the AI runtime.
  std::tm tm{};
  std::istringstream ss(deprecatedAt);
  ss >> std::get_time(&tm, "%Y-%m-%d");
  if (ss.fail()) return 0;
  std::time_t t = std::mktime(&tm);
  if (t == -1) return 0;
  auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  return static_cast<long>((now - t) / 86400);
}

void CriticalEventSequence::add_vector(const RealityEvent& vector) { vectors[vector.id] = vector; }
std::optional<RealityEvent*> CriticalEventSequence::get_vector(const std::string& vectorId) {
  auto it = vectors.find(vectorId);
  if (it == vectors.end()) return std::nullopt;
  return &it->second;
}
std::vector<RealityEvent*> CriticalEventSequence::active_vectors() {
  std::vector<RealityEvent*> out;
  for (auto& [_, v] : vectors) if (v.is_active()) out.push_back(&v);
  return out;
}
std::vector<RealityEvent> CriticalEventSequence::all_vectors() const {
  std::vector<RealityEvent> out;
  for (const auto& [_, v] : vectors) out.push_back(v);
  return out;
}
std::pair<bool, std::vector<std::string>> CriticalEventSequence::validate() const {
  bool hasInitial = false, hasOutput = false;
  for (const auto& [_, v] : vectors) {
    hasInitial = hasInitial || v.isInitial;
    hasOutput = hasOutput || !v.output_vectors().empty();
  }
  std::vector<std::string> errors;
  if (!hasInitial) errors.push_back("CriticalEventSequence must have at least one initial vector");
  if (!hasOutput) errors.push_back("CriticalEventSequence must have at least one vector with output");
  return {errors.empty(), errors};
}
SequenceResult CriticalEventSequence::transition(const Vector& input, std::optional<ComparatorType> overrideType) {
  for (auto& [_, v] : vectors) v.clear_was_just_matched();
  SequenceResult result;
  // Pair each pending successor id with the chain its activator carried —
  // mirrors the pendingActivations map in CriticalEventSequence.ts so the
  // newly-activated successor inherits the full evidence trail.
  std::map<std::string, std::vector<std::string>> pending;
  auto active = active_vectors();
  for (auto* v : active) {
    auto tr = v->transition(input, overrideType);
    if (!tr.matched) continue;
    result.matchedVectors.push_back(v->id);
    if (!v->output_vectors().empty()) v->set_was_just_matched();
    for (const auto& nid : tr.nextVectorIds) {
      if (!pending.count(nid)) pending[nid] = tr.provenanceChain;
    }
    result.assertedOutputs.insert(result.assertedOutputs.end(), tr.outputVectors.begin(), tr.outputVectors.end());
  }
  for (const auto& [id, chain] : pending) {
    auto it = vectors.find(id);
    if (it != vectors.end() && !it->second.is_active()) {
      it->second.set_active(chain);
      result.activatedVectors.push_back(id);
    }
  }
  return result;
}
// Every event back to its loaded state, wasJustMatched included (SURFACE_SPEC.md,
// "Already-settled instances", RealityEngine_CI#464). Keeping it left a reset
// engine reporting a match from a step its own histories no longer held, so the
// same machine exported differently here than on LSP immediately after a reset.
void CriticalEventSequence::reset() {
  for (auto& [_, v] : vectors) {
    v.isInitial ? v.set_active() : v.clear_active();
    v.clear_was_just_matched();
  }
}
// `vectors` is a std::map keyed by event id, so this is already id-sorted and
// agrees with Scala's `getInitialVectorIds.sorted` without a second sort.
std::vector<std::string> CriticalEventSequence::initial_vector_ids() const {
  std::vector<std::string> out;
  for (const auto& [id, v] : vectors) {
    if (v.isInitial) out.push_back(id);
  }
  return out;
}

Json CriticalEventSequence::to_json() const {
  Json::Array arr;
  Json::Array initials;
  Json::Array outputs;
  for (const auto& [id, v] : vectors) {
    arr.push_back(v.to_json());
    if (v.isInitial) initials.emplace_back(id);
    if (!v.output_vectors().empty()) outputs.emplace_back(id);
  }
  Json::Object out{{"id", id}, {"name", name}, {"events", arr}, {"initialEventIds", initials}, {"outputEventIds", outputs}, {"metadata", metadata}};
  if (!schemaVersion.empty()) out["schemaVersion"] = schemaVersion;
  if (!deprecatedAt.empty())  out["deprecatedAt"]  = deprecatedAt;
  if (!replacedBy.empty())    out["replacedBy"]    = replacedBy;
  if (!bus.empty())           out["bus"]           = bus;
  return out;
}

OutputArbiter::OutputArbiter(ArbiterRule r) : rule(r) {}
ArbiterRule OutputArbiter::get_rule() const { return rule; }
void OutputArbiter::set_rule(ArbiterRule r) { rule = r; }
OutputArbiter::Decision OutputArbiter::arbitrate(const std::map<std::string, std::vector<OutputVector>>& sequenceOutputs, int totalSequences) const {
  std::vector<OutputVector> all;
  int withOutput = 0;
  for (const auto& [_, outs] : sequenceOutputs) {
    if (!outs.empty()) ++withOutput;
    all.insert(all.end(), outs.begin(), outs.end());
  }
  bool should = false;
  if (rule == ArbiterRule::And) should = withOutput == totalSequences && totalSequences > 0;
  if (rule == ArbiterRule::Or) should = withOutput > 0;
  if (rule == ArbiterRule::Passthrough) should = !all.empty();
  std::optional<OutputVector> output;
  if (should && !all.empty()) {
    // `sources` names the OUTPUT events folded here; `provenance` names the
    // INPUT events that caused them. Different facts, and both contractual
    // (SURFACE_SPEC.md, "A combined machine output reports both where it came
    // from and what it is").
    //
    // This runtime carried only `provenance`, Scala only `sources`, so a
    // consumer asking either question got an answer from some runtimes and
    // null from the rest (RealityEngine_CI#410).
    Json::Array sources;
    std::vector<AssertedOutputMember> members;
    members.reserve(all.size());
    for (const auto& o : all) {
      sources.emplace_back(o.id);
      members.push_back({o.id, o.vector, o.provenance});
    }
    output = OutputVector{make_id("machine-output"), all.front().vector,
                          {{"arbiter", true},
                           {"combinedFrom", static_cast<double>(all.size())},
                           {"sources", sources}},
                          now_ms(), all.front().provenance, std::move(members)};
  }
  return {should, output, rule, totalSequences, withOutput};
}

Machine::Machine(std::string machineName, std::string machineDescription, ArbiterRule arbiterRule, std::optional<PerceptualMapping> mapping, std::string machineId)
  : id(std::move(machineId)), name(std::move(machineName)), description(std::move(machineDescription)),
    perceptualMapping(std::move(mapping)), arbiter(arbiterRule) {}
void Machine::add_sequence(const CriticalEventSequence& sequence) { sequences[sequence.id] = sequence; }
void Machine::remove_sequence(const std::string& sequenceId) { sequences.erase(sequenceId); }
std::string machine_domain(const Machine& m) {
  auto it = m.metadata.find("domain");
  if (it == m.metadata.end() || !it->second.is_string()) return "";
  return it->second.as_string();
}
bool machine_order_less(const Machine& a, const Machine& b) {
  const std::string da = machine_domain(a), db = machine_domain(b);
  if (da != db) return da < db;
  if (a.name != b.name) return a.name < b.name;
  return a.id < b.id;
}
std::vector<Machine> machines_in_canonical_order(const std::map<std::string, Machine>& machines) {
  std::vector<Machine> out;
  out.reserve(machines.size());
  for (const auto& [_, m] : machines) out.push_back(m);
  std::sort(out.begin(), out.end(), machine_order_less);
  return out;
}

std::vector<CriticalEventSequence> Machine::all_sequences() const {
  // Canonical order: by name, then id.  The map is keyed by id, and ids are
  // generated per runtime, so map order varied between engines for the same
  // corpus — the "MEMORY ALERT SET / RESET" divergence.
  std::vector<CriticalEventSequence> out;
  for (const auto& [_, s] : sequences) out.push_back(s);
  std::sort(out.begin(), out.end(), [](const CriticalEventSequence& x, const CriticalEventSequence& y) {
    if (x.name != y.name) return x.name < y.name;
    return x.id < y.id;
  });
  return out;
}
std::vector<std::string> Machine::sequence_ids() const {
  // Mirror all_sequences() so ids and sequences line up positionally.
  std::vector<std::string> out;
  for (const auto& s : all_sequences()) out.push_back(s.id);
  return out;
}
int Machine::sequence_count() const { return static_cast<int>(sequences.size()); }
int Machine::total_vector_count() const {
  int total = 0;
  for (const auto& [_, s] : sequences) total += static_cast<int>(s.all_vectors().size());
  return total;
}
ArbiterRule Machine::arbiter_rule() const { return arbiter.get_rule(); }
MachineTransitionResult Machine::process_input(const Vector& input, std::optional<ComparatorType> overrideType,
                                               const std::map<std::string, Vector>* busInputs) {
  // A registry copy does not perceive reality — see `transitionsInhibited`.
  // Returns the shape of a machine that matched nothing: no sequence results,
  // no output, no state change. Deliberately silent rather than throwing, so
  // the refusal is a no-op at the seam rather than an error surfaced to a
  // caller that has no way to act on it.
  if (transitionsInhibited) {
    return {input, now_ms(), {}, std::nullopt,
            {to_string(arbiter.get_rule()), 0, 0, false}, std::nullopt};
  }
  std::map<std::string, SequenceResult> seqResults;
  std::map<std::string, std::vector<OutputVector>> seqOutputs;
  int mainSequences = 0;
  for (auto& [seqId, seq] : sequences) {
    if (!seq.bus.empty()) {
      // Bound to a bus: its own input, and kept out of the machine's output.
      const Vector* in = nullptr;
      if (busInputs) {
        auto it = busInputs->find(seq.bus);
        if (it != busInputs->end()) in = &it->second;
      }
      Vector zeros;
      if (!in) {
        auto b = buses.find(seq.bus);
        zeros.assign(b != buses.end() ? static_cast<size_t>(b->second.first.length) : 0, 0.0);
        in = &zeros;
      }
      seqResults[seqId] = seq.transition(*in, overrideType);
      continue;
    }
    ++mainSequences;
    auto result = seq.transition(input, overrideType);
    seqOutputs[seqId] = result.assertedOutputs;
    seqResults[seqId] = std::move(result);
  }
  auto decision = arbiter.arbitrate(seqOutputs, mainSequences);

  // The fold, alongside the arbiter's pick. Same inputs the step folds — every
  // asserted output, in the arbiter's canonical order — and the same
  // transformation, so the two surfaces cannot report different values for the
  // same transition. chainTop is the declared outputAlphabetTop and cannot be
  // derived from bitsPerElement, which is the representable range rather than
  // the chain (RealityEngine_CI#158).
  std::optional<Vector> merged;
  if (decision.shouldOutput) {
    std::vector<Vector> values;
    for (const auto& [_, outs] : seqOutputs)
      for (const auto& o : outs) values.push_back(o.vector);
    const bool binary = perceptualMapping && binary_read(*perceptualMapping);
    if (!values.empty())
      merged = binary ? binary_fold(values, outputMergeTransformation,
                                    perceptualMapping ? perceptualMapping->outputAlphabetTop : std::nullopt)
                      : fold_outputs(values, outputMergeTransformation,
                                     perceptualMapping ? perceptualMapping->outputAlphabetTop
                                                       : std::nullopt,
                                     &outputAlphabet);
  }

  return {input, now_ms(), seqResults, decision.machineOutput,
          {to_string(decision.rule), decision.totalInputs,
           decision.sequencesWithOutput, decision.shouldOutput},
          merged};
}
void Machine::reset() { for (auto& [_, s] : sequences) s.reset(); }
Json Machine::to_json(bool full) const {
  Json::Array seqIds;
  for (const auto& id : sequence_ids()) seqIds.emplace_back(id);
  // Via all_sequences() so the serialized order is canonical (name, id).
  // Iterating `sequences` directly walks the map in id order, and ids are
  // generated per runtime — which is what kept /api/machines diverging from
  // Scala and LSP even after both had adopted the canonical rule.
  Json::Array seqs;
  for (const auto& s : all_sequences()) {
    if (full) {
      seqs.push_back(s.to_json());
      continue;
    }
    // The summary carries initialEventIds as well as id and name. It is not
    // decoration: the Scala Perception Engine builds its machine corpus from
    // GET /api/machines and reads this key in
    // RealityEngine_Scala/perception-engine/.../perception/MachineCorpus.scala
    // `provenance()`, which ends `.toOption.getOrElse(Vector.empty)` — so an RE
    // that omits it hands the PE an empty audit trail and raises nothing, in
    // contradiction of that method's own documented expectation that a fired
    // sequence yields a non-empty one. The alternative this rejects is a
    // full-detail request per machine to read one field.
    Json::Array initials;
    for (const auto& initialId : s.initial_vector_ids()) initials.emplace_back(initialId);
    seqs.push_back(Json::Object{{"id", s.id}, {"name", s.name}, {"initialEventIds", initials}});
  }
  Json mapping = nullptr;
  if (perceptualMapping) mapping = reality::to_json(*perceptualMapping);
  Json::Object out{
    {"id", id}, {"name", name}, {"description", description}, {"matchAlgorithm", to_string(matchAlgorithm)},
    {"outputMergeTransformation", to_string(outputMergeTransformation)},
    {"outputMergeLocked", outputMergeLocked},
    {"arbiterRule", to_string(arbiter.get_rule())}, {"sequenceCount", static_cast<double>(sequence_count())},
    {"totalEvents", static_cast<double>(total_vector_count())}, {"sequenceIds", seqIds}, {"sequences", seqs},
    {"metadata", metadata}, {"perceptualMapping", mapping}
  };
  if (cloneOf) {
    out["cloneOf"] = *cloneOf;
    out["assetId"] = assetId;
    out["envelopeId"] = envelopeId;
  }
  return out;
}

PerceptualSpace::PerceptualSpace(int dim) : values(static_cast<size_t>(dim < 0 ? 0 : dim), 0.0) {}
int PerceptualSpace::dimension() const { return static_cast<int>(values.size()); }
const Vector& PerceptualSpace::vector() const { return values; }
void PerceptualSpace::set_vector(const Vector& v) {
  if (v.size() > values.size()) grow_to(static_cast<int>(v.size()));
  for (size_t i = 0; i < v.size(); ++i) values[i] = v[i];
  for (size_t i = v.size(); i < values.size(); ++i) values[i] = 0.0;
}
void PerceptualSpace::grow_to(int newDimension) {
  if (newDimension <= static_cast<int>(values.size())) return;
  values.resize(static_cast<size_t>(newDimension), 0.0);
}
void PerceptualSpace::reset() { std::fill(values.begin(), values.end(), 0.0); }
Vector PerceptualSpace::extract_machine_input(const PerceptualMapping& mapping) const {
  if (mapping.input.offset < 0 || mapping.input.length < 0 || mapping.input.offset + mapping.input.length > static_cast<int>(values.size()))
    throw std::out_of_range("Input mapping outside perceptual space");
  return Vector(values.begin() + mapping.input.offset, values.begin() + mapping.input.offset + mapping.input.length);
}
void PerceptualSpace::merge_machine_output(const Vector& output, const PerceptualMapping& mapping) {
  int n = std::min<int>(mapping.output.length, static_cast<int>(output.size()));
  if (mapping.output.offset < 0 || mapping.output.offset + n > static_cast<int>(values.size())) throw std::out_of_range("Output mapping outside perceptual space");
  for (int i = 0; i < n; ++i) values[static_cast<size_t>(mapping.output.offset + i)] = output[static_cast<size_t>(i)];
}
void PerceptualSpace::update_region(int offset, const Vector& regionValues) {
  if (offset < 0 || offset + static_cast<int>(regionValues.size()) > static_cast<int>(values.size())) throw std::out_of_range("Region outside perceptual space");
  std::copy(regionValues.begin(), regionValues.end(), values.begin() + offset);
}

std::map<std::string, bool> PerceptualSpaceRuntime::transitions_inhibited() const {
  std::map<std::string, bool> out;
  for (const auto& [id, m] : machines) out[id] = m.transitionsInhibited;
  return out;
}

bool PerceptualSpaceRuntime::set_transitions_inhibited(const std::string& id, bool value) {
  auto it = machines.find(id);
  if (it == machines.end()) return false;
  it->second.transitionsInhibited = value;
  return true;
}

void PerceptualSpaceRuntime::set_transitions_inhibited_all(bool value) {
  for (auto& [_, m] : machines) m.transitionsInhibited = value;
}

std::optional<MachineTransitionResult> PerceptualSpaceRuntime::process_machine(
    const std::string& machineId, const Vector& input,
    std::optional<ComparatorType> overrideType) {
  auto it = machines.find(machineId);
  if (it == machines.end()) return std::nullopt;
  return it->second.process_input(input, overrideType);
}

std::optional<MachineTransitionResult> PerceptualSpaceRuntime::whatif_machine(
    const std::string& machineId, const Vector& input,
    std::optional<ComparatorType> overrideType) const {
  auto it = machines.find(machineId);
  if (it == machines.end()) return std::nullopt;
  Machine copy = it->second;
  // The copy is not the machine the universe observes, so nothing forks by
  // letting it transition — which is the whole condition inhibition exists to
  // prevent. Clearing it here is what makes this a what-if rather than a
  // second way to ask a machine that refuses to answer.
  copy.transitionsInhibited = false;
  return copy.process_input(input, overrideType);
}

std::vector<EngineProcessOutput> PerceptualSpaceRuntime::process_across_machines(const Vector& input) {
  // 1. Atomic collection. The machine set is sampled once, as one consistent
  //    view, so a machine added or removed partway cannot appear in some
  //    results and not others (RealityEngine_CI#254, property 1). Pointers into
  //    `machines` stay valid for the call: the caller holds the runtime lock.
  // A Universal Reality Event is decomposed; anything else is applied whole.
  //
  // Length decides, against the declared dimension. The route previously handed
  // the raw vector to every machine, so a universal event met a machine whose
  // input region is a handful of cells, matched nothing, and returned a
  // well-formed empty result — indistinguishable from a universe in which
  // nothing fired (RealityEngine_CI#267).
  //
  // The slice is `extract_machine_input`'s, which is what /api/perceive already
  // uses: a machine's input is the region at its declared mapping. That makes
  // this the mirror of merge_machine_output, and it parallelises over the same
  // partition for the same reason — the regions are declared and independent.
  const bool universal = static_cast<int>(input.size()) == space.dimension();

  struct Job { const std::string* id; Machine* machine; Vector slice; };
  std::vector<Job> jobs;
  jobs.reserve(machines.size());
  for (auto& [id, m] : machines) {
    if (!universal) { jobs.push_back({&id, &m, input}); continue; }
    // A machine mapped outside the presented space contributes nothing rather
    // than raising: a partial space is usable, and refusing would make it not.
    if (!m.perceptualMapping) continue;
    const auto& region = m.perceptualMapping->input;
    if (region.offset < 0 || region.length < 0 ||
        region.offset + region.length > static_cast<int>(input.size())) continue;
    jobs.push_back({&id, &m,
                    Vector(input.begin() + region.offset,
                           input.begin() + region.offset + region.length)});
  }

  // 2. Machine-level parallelism, on the pool the step phase already uses.
  //    Machines are independent at this boundary — process_input touches only
  //    its own machine's sequences.
  std::vector<std::optional<EngineProcessOutput>> results(jobs.size());
  std::vector<std::future<std::optional<EngineProcessOutput>>> futures;
  futures.reserve(jobs.size());
  auto& pool = domain_workers();
  if (!pool.try_reserve(jobs.size())) throw std::runtime_error("Domain worker queue is full");
  size_t unsubmitted = jobs.size();
  try {
    for (const auto& job : jobs) {
      auto future = pool.submit_reserved([job]() -> std::optional<EngineProcessOutput> {
        auto r = job.machine->process_input(job.slice);
        if (!r.machineOutput) return std::nullopt;
        return EngineProcessOutput{std::move(*r.machineOutput), std::move(r.mergedOutput)};
      });
      --unsubmitted;
      futures.push_back(std::move(future));
    }
  } catch (...) {
    if (unsubmitted > 0) pool.release_reservation(unsubmitted);
    throw;
  }
  // 3. Atomic join, in snapshot order. Results are placed by index rather than
  //    appended on completion, so the output order is canonical regardless of
  //    which worker finished first.
  for (size_t i = 0; i < futures.size(); ++i) results[i] = futures[i].get();

  std::vector<EngineProcessOutput> outputs;
  outputs.reserve(results.size());
  for (auto& r : results) if (r) outputs.push_back(std::move(*r));
  return outputs;
}

void PerceptualSpace::set_cell(int cell, double value) {
  if (cell < 0 || cell >= static_cast<int>(values.size())) throw std::out_of_range("Region outside perceptual space");
  values[static_cast<size_t>(cell)] = value;
}

PerceptionMapper::PerceptionMapper(int universalDimension) : dimension(universalDimension), space(universalDimension) {}
Vector PerceptionMapper::resolve_input_event_vector(const Vector& universalInputSpace, const PerceptualMapping& mapping) {
  space.set_vector(universalInputSpace);
  if (space.dimension() > dimension) dimension = space.dimension();
  return space.extract_machine_input(mapping);
}
Vector PerceptionMapper::resolve_input_event_vector_for_machine(const Vector& universalInputSpace, const Machine& machine) {
  if (!machine.perceptualMapping) throw std::invalid_argument("Machine has no perceptual mapping");
  return resolve_input_event_vector(universalInputSpace, *machine.perceptualMapping);
}
std::map<std::string, Vector> PerceptionMapper::resolve_inputs_for_machines(const Vector& universalInputSpace, const std::map<std::string, Machine>& machines) {
  space.set_vector(universalInputSpace);
  if (space.dimension() > dimension) dimension = space.dimension();
  std::map<std::string, Vector> out;
  for (const auto& [id, m] : machines) if (m.perceptualMapping) out[id] = space.extract_machine_input(*m.perceptualMapping);
  return out;
}
void PerceptionMapper::merge_output_into_perceptual_space(const Vector& outputVector, const PerceptualMapping& mapping) { space.merge_machine_output(outputVector, mapping); }
PerceptualSpace& PerceptionMapper::perceptual_space() { return space; }
const PerceptualSpace& PerceptionMapper::perceptual_space() const { return space; }
void PerceptionMapper::reset() { space.reset(); }
Json PerceptionMapper::diagnostic_mapping(const Vector& universalInputSpace, const std::map<std::string, Machine>& machines) {
  Json::Array nonzero;
  for (size_t i = 0; i < universalInputSpace.size(); ++i) if (universalInputSpace[i] != 0.0) nonzero.push_back(Json::Object{{"index", static_cast<double>(i)}, {"value", universalInputSpace[i]}});
  auto resolved = resolve_inputs_for_machines(universalInputSpace, machines);
  Json::Array mappings;
  for (const auto& [id, m] : machines) if (m.perceptualMapping) mappings.push_back(Json::Object{
    {"machineId", id}, {"machineName", m.name}, {"inputMapping", to_json(m.perceptualMapping->input)}, {"resolvedInput", json::numbers(resolved[id])}
  });
  return Json::Object{{"universalSpace", Json::Object{{"dimension", static_cast<double>(dimension)}, {"nonZeroValues", nonzero}}}, {"machineMappings", mappings}};
}

PerceptualSpaceRuntime::PerceptualSpaceRuntime(int dim) : initialDimension(dim < 0 ? 0 : dim), space(dim < 0 ? 0 : dim) {}
int PerceptualSpaceRuntime::dimension() const { return space.dimension(); }
int PerceptualSpaceRuntime::required_dimension() const {
  int req = 0;
  for (const auto& [_, m] : machines) {
    if (!m.perceptualMapping) continue;
    req = std::max(req, m.perceptualMapping->input.offset + m.perceptualMapping->input.length);
    req = std::max(req, m.perceptualMapping->output.offset + m.perceptualMapping->output.length);
  }
  return req;
}
bool PerceptualSpaceRuntime::widen_to(int requested) {
  if (requested < required_dimension() || requested < space.dimension()) return false;
  space.grow_to(requested);
  return true;
}
long PerceptualSpaceRuntime::mapping_version() const { return mappingVersion; }
CesCoverageRegistry& PerceptualSpaceRuntime::ces_coverage() { return coverage; }
const CesCoverageRegistry& PerceptualSpaceRuntime::ces_coverage() const { return coverage; }
SemanticAuditLog& PerceptualSpaceRuntime::semantic_audit() { return semanticAudit; }
const SemanticAuditLog& PerceptualSpaceRuntime::semantic_audit() const { return semanticAudit; }
void PerceptualSpaceRuntime::add_machine(const Machine& machine) {
  if (!machine.perceptualMapping) throw std::invalid_argument("Machine has no perceptual mapping");
  const auto& mapping = *machine.perceptualMapping;
  int needed = std::max(mapping.input.offset + mapping.input.length,
                        mapping.output.offset + mapping.output.length);
  for (const auto& [_, regions] : machine.buses)
    needed = std::max({needed, regions.first.offset + regions.first.length,
                       regions.second.offset + regions.second.length});
  if (needed > space.dimension()) {
    space.grow_to(needed);
  }
  machines[machine.id] = machine;
  ++mappingVersion;
  edgesDirty = true;

  // Compose / meta-CES subscriptions — declared in
  // metadata.compose.subscriptions = [{ producerMachineId,
  // producerSequenceId, bitOffset }].  Mirrors the AI side; lets a meta
  // machine run as a normal CES over an event-bus region of PE.
  auto composeIt = machine.metadata.find("compose");
  if (composeIt != machine.metadata.end() && composeIt->second.is_object()) {
    const auto& compose = composeIt->second;
    auto subsField = compose.at("subscriptions");
    if (subsField.is_array()) {
      for (const auto& sub : subsField.array()) {
        if (!sub.is_object()) continue;
        std::string pm = sub.at("producerMachineId").as_string();
        std::string ps = sub.at("producerSequenceId").as_string();
        int bit = static_cast<int>(sub.at("bitOffset").as_number(-1));
        if (pm.empty() || ps.empty() || bit < 0) continue;
        eventBusSubscriptions[pm + "|" + ps].push_back({machine.id, bit, pm, ps});
        if (bit + 1 > space.dimension()) space.grow_to(bit + 1);
      }
    }
  }
}
bool PerceptualSpaceRuntime::replace_machine(const Machine& machine) {
  auto it = machines.find(machine.id);
  if (it == machines.end() || !machine.perceptualMapping) return false;
  const auto& mapping = *machine.perceptualMapping;
  int needed = std::max(mapping.input.offset + mapping.input.length,
                        mapping.output.offset + mapping.output.length);
  for (const auto& [_, regions] : machine.buses)
    needed = std::max({needed, regions.first.offset + regions.first.length,
                       regions.second.offset + regions.second.length});
  if (needed > space.dimension()) space.grow_to(needed);
  it->second = machine;
  ++mappingVersion;
  edgesDirty = true;
  return true;
}

bool PerceptualSpaceRuntime::remove_machine(const std::string& machineId) {
  bool removed = machines.erase(machineId) > 0;
  if (removed) { ++mappingVersion; edgesDirty = true; }
  // Drop subscriptions this machine had registered.
  for (auto it = eventBusSubscriptions.begin(); it != eventBusSubscriptions.end(); ) {
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(),
      [&](const ComposeSubscription& s) { return s.subscriberMachineId == machineId; }), list.end());
    if (list.empty()) it = eventBusSubscriptions.erase(it); else ++it;
  }
  return removed;
}
size_t PerceptualSpaceRuntime::event_bus_subscription_count() const {
  size_t n = 0;
  for (const auto& [_, list] : eventBusSubscriptions) n += list.size();
  return n;
}
std::vector<EventBusWrite> PerceptualSpaceRuntime::apply_event_bus(const std::vector<MachineFirings>& firings) {
  if (eventBusSubscriptions.empty()) return {};
  std::vector<EventBusWrite> writes;
  std::set<std::string> seen;
  // Driven by the machines' FIRINGS, not by mergeBatch, and iterating the
  // contributing set rather than a scalar (FOLD_PLACEMENT.md 5).
  //
  // Two separate corrections live in that sentence. Subscriptions are keyed on
  // machineId + "|" + sequenceId, so a folded operation with no single
  // sequenceId would either match nothing — meta and compose machines never
  // firing again — or match one arbitrarily chosen member, which is the same
  // arbitrary pick the fold was introduced to remove.
  //
  // And the source has to be the firings rather than the batch, because §2 lets
  // a fold REFUSE: the Łukasiewicz pair without a declared chain top yields no
  // value, so the machine contributes no operation. Reading the bus off
  // mergeBatch would let that refusal retract the machine's firings along with
  // its value, and §5 requires every subscription that would have fired to still
  // fire. A refusal withdraws the value, not the Reality Events — which CESs
  // completed is independent of whether the fold could present their fold.
  //
  // The dedup key already carried the sequence, so it needed no change: every
  // (producer machine, producer sequence) subscription that fired before still
  // fires, once. This is the one consumer whose behaviour must be IDENTICAL
  // rather than merely analogous, because these writes go into the perceptual
  // space.
  for (const auto& f : firings) {
    for (const auto& sequenceId : f.sequenceIds) {
      auto it = eventBusSubscriptions.find(f.machineId + "|" + sequenceId);
      if (it == eventBusSubscriptions.end()) continue;
      for (const auto& sub : it->second) {
        std::string dedup = sub.subscriberMachineId + "|" + std::to_string(sub.bitOffset)
                          + "|" + f.machineId + "|" + sequenceId;
        if (!seen.insert(dedup).second) continue;
        // provenance is the machine's union rather than this sequence's own
        // chain: the folded record does not keep them apart, and for a single
        // contributor — which is every subscription in the corpus today — the
        // union IS that sequence's chain.
        writes.push_back({f.machineId, sequenceId, sub.subscriberMachineId, sub.bitOffset, 1.0, f.provenance});
        latchedEventBits.insert(sub.bitOffset);
      }
    }
  }
  std::sort(writes.begin(), writes.end(), [](const EventBusWrite& a, const EventBusWrite& b) {
    if (a.subscriberMachineId != b.subscriberMachineId) return a.subscriberMachineId < b.subscriberMachineId;
    if (a.bitOffset != b.bitOffset) return a.bitOffset < b.bitOffset;
    if (a.producerMachineId != b.producerMachineId) return a.producerMachineId < b.producerMachineId;
    return a.producerSequenceId < b.producerSequenceId;
  });
  for (const auto& w : writes) {
    space.update_region(w.bitOffset, Vector{w.value});
  }
  return writes;
}
void PerceptualSpaceRuntime::configure(std::vector<Vector> inputSequence, RegionMapping inputRegion, long delay, std::optional<int> maxSteps) {
  configuredInputSequence = std::move(inputSequence);
  configuredInputRegion = inputRegion;
  configuredStepDelayMs = delay;
  configuredMaxSteps = maxSteps;
  configured = true;
  reset();
  configured = true;
}
void PerceptualSpaceRuntime::start() { if (!configured) throw std::runtime_error("Simulation not configured"); running = true; }
void PerceptualSpaceRuntime::stop() { running = false; }
const Machine* PerceptualSpaceRuntime::running_machine(const std::string& machineId) const {
  auto it = machines.find(machineId);
  return it == machines.end() ? nullptr : &it->second;
}
const std::map<std::string, Machine>& PerceptualSpaceRuntime::running_machines() const {
  return machines;
}
bool PerceptualSpaceRuntime::set_output_merge_transformation(const std::string& machineId,
                                                               OutputMergeTransformation t) {
  auto it = machines.find(machineId);
  if (it == machines.end()) return false;
  it->second.outputMergeTransformation = t;
  return true;
}
bool PerceptualSpaceRuntime::set_output_merge_locked(const std::string& machineId, bool locked) {
  auto it = machines.find(machineId);
  if (it == machines.end()) return false;
  it->second.outputMergeLocked = locked;
  return true;
}
bool Machine::output_latched(const std::string& sequenceId, const std::string& eventId) const {
  auto s = sequences.find(sequenceId);
  if (s != sequences.end()) {
    const auto& events = s->second.event_map();
    auto e = events.find(eventId);
    if (e != events.end() && e->second.latchedOutput) return *e->second.latchedOutput;
    if (s->second.latchedOutput) return *s->second.latchedOutput;
  }
  return latchedOutput.value_or(false);
}

std::vector<int> PerceptualSpaceRuntime::apply_output_latches(
    SimulationStep& step, const std::map<std::pair<std::string, int>, std::vector<char>>& latchedWrites) {
  // A presentation replaces what the region held: every cell it writes takes
  // the presented value, latched when a latched final event wrote it.
  std::set<std::pair<std::string, int>> presented;
  for (const auto& op : step.mergeBatch) {
    if (op.hold) continue;
    const auto key = std::make_pair(op.machineId, op.region.offset);
    presented.insert(key);
    HeldRegion& h = heldOutputs[key];
    h.machineName = op.machineName;
    h.transformation = op.outputMergeTransformation;
    h.region = op.region;
    h.values = op.values;
    h.latched.assign(op.values.size(), 0);
    auto lw = latchedWrites.find(key);
    for (size_t i = 0; i < op.values.size(); ++i)
      if (op.values[i] != kDontCareSymbol && lw != latchedWrites.end() && i < lw->second.size())
        h.latched[i] = lw->second[i];
  }
  // A region not presented now: latched cells hold, every other cell is -1.
  std::vector<int> dontCare;
  for (auto it = heldOutputs.begin(); it != heldOutputs.end();) {
    if (!machines.count(it->first.first)) { it = heldOutputs.erase(it); continue; }
    if (presented.count(it->first)) { ++it; continue; }
    HeldRegion& h = it->second;
    bool anyLatched = false;
    for (size_t i = 0; i < h.values.size(); ++i) {
      if (h.latched[i]) anyLatched = true;
      else h.values[i] = kDontCareSymbol;
    }
    if (anyLatched) {
      MergeOperation hold;
      hold.region = h.region;
      hold.machineId = it->first.first;
      hold.machineName = h.machineName;
      hold.outputMergeTransformation = h.transformation;
      hold.values = h.values;
      hold.hold = true;
      step.mergeBatch.push_back(std::move(hold));
    } else {
      for (size_t i = 0; i < h.values.size(); ++i) dontCare.push_back(h.region.offset + static_cast<int>(i));
    }
    ++it;
  }
  return dontCare;
}

std::vector<PerceptualSpaceRuntime::HeldSnapshot> PerceptualSpaceRuntime::held_snapshot() const {
  std::vector<HeldSnapshot> out;
  for (const auto& [key, h] : heldOutputs) {
    if (!machines.count(key.first)) continue;
    HeldSnapshot e;
    e.machine = h.machineName;
    e.region = h.region;
    for (size_t i = 0; i < h.values.size() && i < h.latched.size(); ++i)
      if (h.latched[i]) e.latched.emplace_back(h.region.offset + static_cast<int>(i), h.values[i]);
    out.push_back(std::move(e));
  }
  // Ordered by (machine bytes, region offset): std::string compares bytes.
  std::sort(out.begin(), out.end(), [](const HeldSnapshot& a, const HeldSnapshot& b) {
    if (a.machine != b.machine) return a.machine < b.machine;
    return a.region.offset < b.region.offset;
  });
  return out;
}

void PerceptualSpaceRuntime::restore_held(const std::set<std::string>& machineNames,
                                          const std::vector<HeldSnapshot>& held) {
  std::map<std::string, std::string> idOf;
  for (const auto& [id, m] : machines) idOf[m.name] = id;
  for (const auto& e : held) {
    if (!machineNames.count(e.machine)) continue;
    auto id = idOf.find(e.machine);
    if (id == idOf.end() || e.region.length <= 0) continue;
    HeldRegion h;
    h.machineName = e.machine;
    h.transformation = machines.at(id->second).outputMergeTransformation;
    h.region = e.region;
    h.values.assign(static_cast<size_t>(e.region.length), kDontCareSymbol);
    h.latched.assign(static_cast<size_t>(e.region.length), 0);
    for (const auto& [cell, value] : e.latched) {
      const int i = cell - e.region.offset;
      if (i < 0 || i >= e.region.length) continue;
      h.values[static_cast<size_t>(i)] = value;
      h.latched[static_cast<size_t>(i)] = 1;
    }
    heldOutputs[{id->second, e.region.offset}] = std::move(h);
  }
}

void PerceptualSpaceRuntime::reset() {
  running = false;
  space.reset();
  steps.clear();
  osreHistory.clear();
  isreHistory.clear();
  lastArbitration.clear();
  // Step numbers restart, so the completion point does too (#375).
  if (onStepCommitted) onStepCommitted(-1);
  currentStep = 0;
  // Reset cleared the histories and left this counting, so the first step of a
  // reset engine was stepNumber 19 while its history held one entry. LSP zeroed
  // its step counter here and this did not, which makes `stepNumber` mean
  // something different per runtime the moment anything resets — and the
  // trajectory histories are compared by it (RealityEngine_CI#148).
  immediateStepCount = 0;
  latchedEventBits.clear();
  heldOutputs.clear();
  failSafe.reset_active();
  for (auto& [_, m] : machines) m.reset();
}

Json PerceptualSpaceRuntime::failsafe_json() const {
  Json::Object vecObj;
  for (const auto& [cell, val] : failSafe.vector) {
    vecObj[std::to_string(cell)] = val;
  }
  Json::Array triggers;
  for (int tc : failSafe.triggerCells) triggers.push_back(tc);
  const bool configured = failSafe.configured();
  Json reasonVal = (failSafe.active && !failSafe.reason.empty()) ? Json(failSafe.reason) : Json(nullptr);
  Json stepVal = (failSafe.active && failSafe.activatedAtStep) ? Json(*failSafe.activatedAtStep) : Json(nullptr);
  return Json::Object{
    {"configured", configured},
    {"active", failSafe.active},
    {"reason", std::move(reasonVal)},
    {"triggerCells", std::move(triggers)},
    {"failSafeVector", std::move(vecObj)},
    {"activatedAtStep", std::move(stepVal)},
    {"engineFailSafeVectorAsserted", failSafe.active && configured},
  };
}

std::pair<int, Json> PerceptualSpaceRuntime::set_failsafe(const Json& body) {
  if (!body.is_object()) {
    return {400, Json::Object{{"error", "JSON object required"}}};
  }
  auto vecIt = body.object().find("failSafeVector");
  if (vecIt == body.object().end() || !vecIt->second.is_object()) {
    return {400, Json::Object{{"error", "failSafeVector object is required"}}};
  }
  std::map<int, double> parsedVec;
  for (const auto& [k, v] : vecIt->second.object()) {
    if (k.empty() || !std::all_of(k.begin(), k.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
      return {400, Json::Object{{"error", "invalid cell index: " + k}}};
    }
    int cell = -1;
    try {
      size_t idx = 0;
      long long parsed = std::stoll(k, &idx);
      if (idx != k.size() || parsed < 0 || parsed > 2147483647LL) {
        return {400, Json::Object{{"error", "invalid cell index: " + k}}};
      }
      cell = static_cast<int>(parsed);
    } catch (...) {
      return {400, Json::Object{{"error", "invalid cell index: " + k}}};
    }
    if (!v.is_number() || !std::isfinite(v.as_number())) {
      return {400, Json::Object{{"error", "failSafeVector[" + k + "] must be a finite number"}}};
    }
    parsedVec[cell] = v.as_number();
  }
  std::set<int> triggerSet;
  auto trigIt = body.object().find("triggerCells");
  if (trigIt != body.object().end() && !trigIt->second.is_null()) {
    if (!trigIt->second.is_array()) {
      return {400, Json::Object{{"error", "triggerCells must be an array of non-negative integers"}}};
    }
    for (const auto& item : trigIt->second.array()) {
      if (!item.is_number()) {
        return {400, Json::Object{{"error", "triggerCells entries must be non-negative integers"}}};
      }
      const double d = item.as_number();
      if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d || d > 2147483647.0) {
        return {400, Json::Object{{"error", "triggerCells entries must be non-negative integers"}}};
      }
      triggerSet.insert(static_cast<int>(d));
    }
  }
  failSafe.vector = std::move(parsedVec);
  failSafe.triggerCells.assign(triggerSet.begin(), triggerSet.end());
  if (!failSafe.configured()) {
    failSafe.reset_active();
  } else {
    const int need = failSafe.max_cell();
    if (need > space.dimension()) space.grow_to(need);
  }
  return {200, failsafe_json()};
}

std::pair<int, Json> PerceptualSpaceRuntime::activate_failsafe(const std::string& reason) {
  if (!failSafe.configured()) {
    return {409, Json::Object{{"error", "failSafeVector is not configured"}}};
  }
  failSafe.active = true;
  failSafe.reason = reason.empty() ? "manual" : reason;
  failSafe.activatedAtStep = immediateStepCount;
  const int need = failSafe.max_cell();
  if (need > space.dimension()) space.grow_to(need);
  for (const auto& [cell, val] : failSafe.vector) {
    space.set_cell(cell, val);
  }
  return {200, failsafe_json()};
}

Json PerceptualSpaceRuntime::release_failsafe() {
  failSafe.reset_active();
  return failsafe_json();
}

void PerceptualSpaceRuntime::apply_failsafe_on_commit(int stepNumber, TrajectoryEntry& osre) {
  if (!failSafe.configured()) return;
  std::map<int, double> osreMap;
  for (const auto& tc : osre.nonZero) {
    osreMap[tc.index] = tc.value;
  }
  if (!failSafe.active && !failSafe.triggerCells.empty()) {
    for (int tc : failSafe.triggerCells) {
      auto it = osreMap.find(tc);
      if (it != osreMap.end() && it->second > 0.0) {
        failSafe.active = true;
        failSafe.reason = "trigger-cell:" + std::to_string(tc);
        failSafe.activatedAtStep = stepNumber;
        break;
      }
    }
  }
  if (!failSafe.active) return;
  const int need = failSafe.max_cell();
  if (need > space.dimension()) space.grow_to(need);
  for (const auto& [cell, val] : failSafe.vector) {
    space.set_cell(cell, val);
    if (val != 0.0) {
      osreMap[cell] = val;
    } else {
      osreMap.erase(cell);
    }
  }
  osre.nonZero.clear();
  for (const auto& [cell, val] : osreMap) {
    if (val != 0.0) osre.nonZero.push_back({cell, val});
  }
}
std::optional<SimulationStep> PerceptualSpaceRuntime::step() {
  if (!configured) throw std::runtime_error("Simulation not configured");
  if (currentStep >= static_cast<int>(configuredInputSequence.size())) { stop(); return std::nullopt; }
  if (configuredMaxSteps && currentStep >= *configuredMaxSteps) { stop(); return std::nullopt; }
  space.update_region(configuredInputRegion.offset, configuredInputSequence[static_cast<size_t>(currentStep)]);
  auto result = run_phases(currentStep, std::nullopt);
  ++currentStep;
  steps.insert(steps.begin(), result);
  if (steps.size() > maxHistory) steps.resize(maxHistory);
  // A run ends on the step that finishes the walk, not on the call after it,
  // so isRunning reads false as soon as the last Reality Event has been applied — as
  // Scala's runtime does (RealityEngine_CI#489).
  if (running && (currentStep >= static_cast<int>(configuredInputSequence.size()) ||
                  (configuredMaxSteps && currentStep >= *configuredMaxSteps))) {
    stop();
  }
  return result;
}
SimulationStep PerceptualSpaceRuntime::process_immediate(const Vector& vector, std::optional<ComparatorType> overrideType) {
  space.set_vector(vector);
  // Re-apply previously-latched event-bus bits so the caller's input
  // vector (which zero-fills past its length) doesn't clobber persistent
  // workflow milestones — same semantic as the AI runtime.
  for (int bit : latchedEventBits) {
    if (bit < space.dimension()) space.update_region(bit, Vector{1.0});
  }
  auto result = run_phases(immediateStepCount++, overrideType);
  steps.insert(steps.begin(), result);
  if (steps.size() > maxHistory) steps.resize(maxHistory);
  return result;
}
namespace {
// Dense vector -> sparse trajectory entry.  Cells absent from the result are
// zero; `length` keeps the dense width so the reconstruction is exact.
TrajectoryEntry sparse_trajectory(int stepNumber, const Vector& dense) {
  TrajectoryEntry entry;
  entry.stepNumber = stepNumber;
  entry.length     = static_cast<int>(dense.size());
  for (size_t i = 0; i < dense.size(); ++i) {
    if (dense[i] != 0.0) entry.nonZero.push_back({static_cast<int>(i), dense[i]});
  }
  return entry;
}

// Render a contributing set as one attribution string. A single-element set
// renders as the bare id, which is what keeps the overwhelmingly common
// one-CES-fired case byte-identical on every surface that reads it.
std::string join_ids(const std::vector<std::string>& ids) {
  std::string out;
  for (const auto& id : ids) {
    if (!out.empty()) out += ",";
    out += id;
  }
  return out;
}
} // namespace

SimulationStep PerceptualSpaceRuntime::run_phases(int stepNumber, std::optional<ComparatorType> overrideType) {
  // ISRE(n) observation point.  This is the input space reality event the
  // corpus is about to be presented with: every machine snapshot below is
  // extracted from exactly this state, so capturing it here — before the first
  // extract_machine_input — records what the corpus read, not an approximation
  // of it.  The arbitration feedback from step n-1 is already merged in; the
  // gap between this and the seed is what arbitration did.
  // B0: the step starts. The universal phases are measured only while
  // phaseDetail is on, decided once here for the whole step.
  stepPhaseActive = phaseDetail;
  if (stepPhaseActive) stepPhaseMark = std::chrono::steady_clock::now();
  // A -1 the previous commit left in the space is a don't-care output cell,
  // never an input: the ISRE reads it as 0 (SURFACE_SPEC 1.6.2, 1.6.3).
  {
    const Vector current = space.vector();
    for (size_t i = 0; i < current.size(); ++i)
      if (current[i] == kDontCareSymbol) space.set_cell(static_cast<int>(i), 0.0);
  }
  TrajectoryEntry isre = sparse_trajectory(stepNumber, space.vector());
  TrajectoryEntry osre;
  tick_step_phase(0);  // B1: ISRE captured

  struct MachinePhaseJob {
    std::string id;
    Machine* machine = nullptr;
    Vector snapshot;
    PerceptualMapping mapping;
    std::map<std::string, Vector> busSlices;  // bus id -> its input region (#972)
  };
  struct PendingOutput {
    std::string sequenceId;
    size_t outputIndex = 0;
    Vector values;
    std::vector<std::string> provenance;
    // Carried from the asserted output's metadata so the governance join can
    // reach it. resolve_governance() matches a rule by sequenceId and values
    // and never sees the output event, so the action has to travel with the
    // pending output or it cannot be recovered later (RealityEngine_CI#365).
    std::string actionCode;
  };
  struct MachinePhaseResult {
    std::string id;
    std::string name;
    Vector snapshot;
    PerceptualMapping mapping;
    MachineTransitionResult transition;
    std::vector<PendingOutput> pendingOutputs;
    // A bus-bound CES's outputs, by bus: presented on the bus's output region,
    // never folded into the machine's own output (#972).
    std::map<std::string, std::vector<PendingOutput>> busOutputs;
  };

  std::vector<MachinePhaseJob> jobs;
  jobs.reserve(machines.size());
  for (auto& [id, m] : machines) {
    auto mapping = *m.perceptualMapping;
    std::map<std::string, Vector> busSlices;
    for (const auto& [busId, regions] : m.buses)
      busSlices[busId] = space.extract_machine_input(PerceptualMapping{regions.first, regions.second, std::nullopt, std::nullopt});
    jobs.push_back({id, &m, space.extract_machine_input(mapping), mapping, std::move(busSlices)});
  }

  std::vector<MachinePhaseResult> results(jobs.size());
  std::vector<std::future<MachinePhaseResult>> futures;
  futures.reserve(jobs.size());
  auto& pool = domain_workers();
  if (!pool.try_reserve(jobs.size())) throw std::runtime_error("Domain worker queue is full");
  size_t unsubmitted = jobs.size();
  try {
    for (const auto& job : jobs) {
      auto future = pool.submit_reserved([job, overrideType]() mutable {
      auto transition = job.machine->process_input(job.snapshot, overrideType, &job.busSlices);
      std::vector<PendingOutput> pendingOutputs;
      std::map<std::string, std::vector<PendingOutput>> busOutputs;
      const auto& seqs = job.machine->sequence_map();
      for (const auto& [sequenceId, sr] : transition.sequenceResults) {
        auto sit = seqs.find(sequenceId);
        if (sit == seqs.end() || sit->second.bus.empty()) continue;
        for (size_t i = 0; i < sr.assertedOutputs.size(); ++i)
          busOutputs[sit->second.bus].push_back({sequenceId, i, sr.assertedOutputs[i].vector,
                                                 sr.assertedOutputs[i].provenance, std::string()});
      }
      if (transition.arbiterMetadata.shouldOutput) {
        for (const auto& [sequenceId, sr] : transition.sequenceResults) {
          if (auto sit = seqs.find(sequenceId); sit != seqs.end() && !sit->second.bus.empty()) continue;
          for (size_t i = 0; i < sr.assertedOutputs.size(); ++i) {
            std::string poAction;
            auto actionIt = sr.assertedOutputs[i].metadata.find("action");
            if (actionIt != sr.assertedOutputs[i].metadata.end() && actionIt->second.is_string()) {
              poAction = actionIt->second.as_string();
            }
            pendingOutputs.push_back({sequenceId, i, sr.assertedOutputs[i].vector,
                                      sr.assertedOutputs[i].provenance, poAction});
          }
        }
      }
      return MachinePhaseResult{
        job.id,
        job.machine->name,
        std::move(job.snapshot),
        job.mapping,
        std::move(transition),
        std::move(pendingOutputs),
        std::move(busOutputs)
      };
      });
      --unsubmitted;
      futures.push_back(std::move(future));
    }
  } catch (...) {
    if (unsubmitted > 0) pool.release_reservation(unsubmitted);
    throw;
  }
  // Phase clock for the serialised region below. `mark` advances at each phase
  // boundary, so every tick() is the cost of exactly the span since the last
  // one and the phases sum to the whole region with nothing unattributed.
  // Scoped accumulator for the sub-phase probes inside merge_build. Unlike
  // `tick` below, these sit in a loop over every machine, so they are gated:
  // when phaseDetail is off the clock is never read and the cost is one
  // predictable branch per region. RAII rather than paired calls so a probe
  // cannot be left unclosed by an early continue.
  struct ScopedNs {
    std::uint64_t* sink;
    std::chrono::steady_clock::time_point t0;
    ScopedNs(bool on, std::uint64_t& s) : sink(on ? &s : nullptr) {
      if (sink) t0 = std::chrono::steady_clock::now();
    }
    ~ScopedNs() {
      if (sink) *sink += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - t0).count());
    }
    // Ends the probe early, where the region it measures finishes before the
    // enclosing scope does. Idempotent, so the destructor is a no-op after it.
    void stop() {
      if (!sink) return;
      *sink += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - t0).count());
      sink = nullptr;
    }
    ScopedNs(const ScopedNs&) = delete;
    ScopedNs& operator=(const ScopedNs&) = delete;
  };
  const bool detail = phaseDetail;

  auto mark = std::chrono::steady_clock::now();
  const auto tick = [&mark]() -> std::uint64_t {
    const auto now = std::chrono::steady_clock::now();
    const auto ns  = std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count();
    mark = now;
    return static_cast<std::uint64_t>(ns);
  };

  for (size_t i = 0; i < futures.size(); ++i) results[i] = futures[i].get();
  tick_step_phase(1);  // B2: every composer joined
  // The barrier itself: how long the main thread spends waiting for the last
  // machine to finish. This is the span RealityEngine_CI#256 proposes to bleed
  // into the OSRE work rather than serialise ahead of it.
  phaseTimings.machineJoinNs += tick();

  // Record CES coverage from every machine's transition.  Done after the
  // parallel phase joins so map writes are serialised by the main thread.
  for (const auto& result : results) {
    auto it = machines.find(result.id);
    if (it != machines.end()) {
      coverage.record(it->second, result.transition);
      semanticAudit.record(it->second, result.transition);
    }
  }

  phaseTimings.coverageNs += tick();

  SimulationStep step;
  step.stepNumber = stepNumber;
  step.timestamp = now_ms();
  // Every machine's completed Reality Events, gathered alongside the merge
  // batch and kept separate from it. The event bus reads this rather than the
  // batch, so a machine whose fold refuses still fires its subscribers.
  std::vector<MachineFirings> stepFirings;
  stepFirings.reserve(results.size());
  // Per (machine, region offset), the cells a latched final event wrote at
  // this step (SURFACE_SPEC "Latched and single-shot outputs", 1.6.3).
  std::map<std::pair<std::string, int>, std::vector<char>> latchedWrites;
  auto noteLatched = [&](const Machine& m, const std::string& machineId, const RegionMapping& region,
                         const auto& outputs) {
    for (const auto& po : outputs) {
      const std::string eventId = po.provenance.empty() ? std::string() : po.provenance.back();
      if (!m.output_latched(po.sequenceId, eventId)) continue;
      auto& cells = latchedWrites[{machineId, region.offset}];
      if (cells.size() < po.values.size()) cells.resize(po.values.size(), 0);
      for (size_t i = 0; i < po.values.size(); ++i)
        if (po.values[i] != kDontCareSymbol) cells[i] = 1;
    }
  };
  for (auto& result : results) {
    // A bus-bound CES presents on its bus's output region, as an entry of its
    // own, folded under `or` (one output is itself), whether or not the
    // machine's main CESs output anything (SURFACE_SPEC "Re-deployment").
    for (const auto& [busId, outs] : result.busOutputs) {
      auto mit = machines.find(result.id);
      if (mit == machines.end() || outs.empty()) continue;
      auto bit = mit->second.buses.find(busId);
      if (bit == mit->second.buses.end()) continue;
      std::vector<Vector> values;
      std::set<std::string> seqIds;
      std::vector<std::string> provenance;
      for (const auto& po : outs) {
        values.push_back(po.values);
        seqIds.insert(po.sequenceId);
        for (const auto& p : po.provenance)
          if (std::find(provenance.begin(), provenance.end(), p) == provenance.end()) provenance.push_back(p);
      }
      auto folded = fold_outputs(values, OutputMergeTransformation::Or, std::nullopt);
      if (!folded) continue;
      MergeOperation busOp;
      busOp.region = bit->second.second;
      busOp.machineId = result.id;
      busOp.machineName = mit->second.name;
      busOp.outputMergeTransformation = OutputMergeTransformation::Or;
      busOp.values = *folded;
      busOp.sequenceIds.assign(seqIds.begin(), seqIds.end());
      busOp.provenance = provenance;
      noteLatched(mit->second, result.id, busOp.region, outs);
      step.mergeBatch.push_back(std::move(busOp));
    }
    // Presenting the machine's output is the Reality Engine's job and the last
    // thing it does in a machine's atomic step. Done here, in the serialised
    // build after the domain-worker futures have joined above — the fold is per
    // machine over its own collection, so it needs nothing from the parallel
    // phase beyond the results it already collapsed to.
    //
    // `pendingOutputs` is that collection: one entry per completed Reality
    // Event. `machineOutput` is a single member of it chosen by the arbiter,
    // and which member that is has differed per runtime — the same corpus
    // presented C++'s pick to the PE and Scala's to its own, which is the
    // divergence in RealityEngine_CI#154. The fold replaces the pick.
    //
    // The fold used to sit BESIDE this position rather than in it: its result
    // was reported as mergedOutputVector and the arbiter still resolved the
    // unfolded collection, so a machine with seven completed Reality Events
    // pushed seven values at the same cell and the cell arbiter settled
    // contention that belonged to the machine. It is computed once here and
    // used twice — the value the PE reads and the value the machine contributes
    // are now one computation, not two things to keep consistent.
    std::vector<Vector> potentialOutputs;
    potentialOutputs.reserve(result.pendingOutputs.size());
    for (const auto& po : result.pendingOutputs) potentialOutputs.push_back(po.values);
    auto machineIt = machines.find(result.id);
    const OutputMergeTransformation transformation =
      machineIt != machines.end() ? machineIt->second.outputMergeTransformation
                                  : OutputMergeTransformation::Or;
    // The chain top is the machine's declared perceptualMapping.outputAlphabetTop.
    // It cannot be derived: `bitsPerElement` is the representable range rather
    // than the chain, so reading k from it would be a guess — FallDetection
    // ranges over {0..4} while declaring 4 bits, which would put strong
    // disjunction at 14 (RealityEngine_CI#158). fold_outputs REFUSES for the
    // Łukasiewicz pair without one — see kRefuseChainFoldWithoutTop — and a
    // refusal is handled below as the machine presenting nothing. Every other
    // transformation ignores it, which is why the two corpus machines that
    // declare a chain fold (both "join") need no top.
    const std::optional<int> chainTop = result.mapping.outputAlphabetTop;
    std::optional<Vector> merged;
    {
      ScopedNs _(detail, phaseTimings.foldNs);
      const bool binary = binary_read(result.mapping);
      merged = binary ? binary_fold(potentialOutputs, transformation, chainTop)
                      : fold_outputs(potentialOutputs, transformation, chainTop,
                                     machineIt != machines.end() ? &machineIt->second.outputAlphabet : nullptr);
    }

    // Named assignment rather than aggregate initialisation: the field order of
    // MachineStepResult is not a contract, and a positional list breaks
    // silently when one is inserted.
    {
    ScopedNs machineResultProbe(detail, phaseTimings.machineResultNs);
    MachineStepResult msr;
    msr.machineId        = result.id;
    msr.machineName      = result.name;
    // Moved, not copied. `results` is not read again after this loop and
    // nothing below touches result.snapshot or result.transition — checked,
    // because a move from a member that is read later is the kind of change
    // that produces an empty vector rather than a compile error.
    msr.inputVector      = std::move(result.snapshot);
    msr.outputVector     = result.transition.machineOutput
                             ? std::optional<Vector>(result.transition.machineOutput->vector)
                             : std::nullopt;
    // outputVector keeps the arbiter's pick so nothing that reads it today
    // changes; mergedOutputVector is what the PE should consume — and it is now
    // the same vector that reaches arbitration, byte for byte.
    msr.mergedOutputVector        = merged;
    msr.outputMergeTransformation = to_string(transformation);
    msr.inputRegion      = result.mapping.input;
    msr.transitionResult = std::move(result.transition);
    if (msr.outputVector || msr.mergedOutputVector) msr.outputRegion = result.mapping.output;
    // The insert was a copy of the whole record — every vector in it, plus the
    // transition result, duplicated for each of 1328 machines every step.
    step.machineResults[result.id] = std::move(msr);
    }

    // Which Reality Events completed, and the evidence behind them. Computed
    // BEFORE the fold's outcome is consulted, and recorded even when the fold
    // declines to produce a value: the event bus is keyed on which CESs
    // completed, and that is a fact about the machine's step rather than a
    // property of the value it managed to present.
    //
    // provenance is the union over the contributors in the order the collection
    // enumerates them, deduplicated, so the evidence chain stays readable.
    // First-seen order rather than sorted: within one sequence the chain is the
    // order the Reality Event actually walked, and sorting it would destroy that.
    MachineFirings firings;
    firings.machineId = result.id;
    std::set<std::string> seenProvenance;
    for (const auto& po : result.pendingOutputs) {
      firings.sequenceIds.push_back(po.sequenceId);
      for (const auto& vid : po.provenance)
        if (seenProvenance.insert(vid).second) firings.provenance.push_back(vid);
    }
    // sequenceIds — sorted and deduplicated (FOLD_PLACEMENT.md 1). The source
    // order is already ascending because MachineTransitionResult::sequenceResults
    // is a std::map, but this is the contract and it is stated rather than
    // inherited: a sequence that asserted several outputs appears once, and the
    // sort is what makes the tie-breaks below "lexicographically smallest"
    // rather than "first enumerated".
    std::sort(firings.sequenceIds.begin(), firings.sequenceIds.end());
    firings.sequenceIds.erase(std::unique(firings.sequenceIds.begin(), firings.sequenceIds.end()),
                              firings.sequenceIds.end());
    if (!firings.sequenceIds.empty()) stepFirings.push_back(firings);

    // No completed Reality Event means no operation, exactly as before. A fold
    // that REFUSED means the same for the VALUE: the machine presents nothing,
    // and nothing is not a zero vector. Contributing zeros here would have the
    // arbiter resolve a region no machine wrote, which is the failure the
    // nullopt return of fold_outputs exists to prevent (FOLD_PLACEMENT.md 2).
    // The firings above are already recorded, so the refusal costs the machine
    // its contribution and not its subscribers.
    if (!merged) continue;

    // Named assignment for the same reason as above — and with more force here,
    // because the positional list this replaced silently mis-assigned the
    // moment the record's shape changed.
    MergeOperation op;
    op.region      = result.mapping.output;
    op.machineId   = result.id;
    op.machineName = machineIt != machines.end() ? machineIt->second.name : std::string();
    op.outputMergeTransformation = transformation;
    op.values      = *merged;
    op.sequenceIds = firings.sequenceIds;
    op.provenance  = firings.provenance;

    if (machineIt != machines.end()) {
      // Governance — the join over the contributors (FOLD_PLACEMENT.md 3).
      //
      // Resolution stays PER CONTRIBUTING SEQUENCE, against that sequence's own
      // asserted values, exactly as before the move. A triggerConfig rule is
      // written for one CES's output and need not match the fold, so resolving
      // against the folded vector would change the matching semantics, and that
      // is not part of this move.
      //
      // The winner is the highest severity_rank — the chain already in
      // arbiter.cpp, GREEN/absent 0 < AMBER 1 < RED 2 < lifeSafety 3 — with ties
      // going to the lexicographically smallest sequenceId. Taking the join is
      // safety-preserving: a RED-governed firing cannot be hidden by a GREEN one
      // that folded beside it, which is precisely what SEVERITY arbitration
      // guaranteed while the machine's own contributions still reached the
      // arbiter separately. 135 of 1328 corpus machines have an outputMatches
      // pattern mapping to more than one RAG code, so the join is load-bearing
      // rather than decorative.
      //
      // The winner's PagingDecision travels WHOLE. Composing one from the
      // ragStatusCode of one rule and the ownerTeam of another would describe no
      // rule that exists, and it is a real on-call rota that reads ownerTeam.
      ScopedNs governanceProbe(detail, phaseTimings.governanceNs);
      int bestRank = -1;
      for (const auto& po : result.pendingOutputs) {
        auto decision = resolve_governance(machineIt->second, po.sequenceId, po.values);
        if (!decision) continue;
        const int rank = severity_rank(decision->ragStatusCode);
        if (rank > bestRank ||
            (rank == bestRank && po.sequenceId < op.governance->sequenceId)) {
          bestRank = rank;
          // The winning decision takes the action of the output that won with
          // it. The decision travels whole, so the action must come from the
          // same contributor rather than from whichever was seen last.
          decision->actionCode = po.actionCode;
          op.governance = std::move(decision);
        }
      }
      // Coverage records the joined decision ONCE per operation. Its totals drop
      // from per-firing to per-machine-per-step; dashboards reading those
      // counters step down with it, and that is the shape of the move rather
      // than a regression.
      governanceProbe.stop();
      ScopedNs coverageProbe(detail, phaseTimings.coveragePagingNs);
      if (op.governance) {
        coverage.record_paging_decision(
            op.governance->ownerTeam.empty()     ? "unrouted" : op.governance->ownerTeam,
            op.governance->processStatus.empty() ? "unknown"  : op.governance->processStatus,
            op.governance->ragStatusCode.empty() ? "unknown"  : op.governance->ragStatusCode,
            op.machineId);
      }
      // Deprecation — the mark is attached when ANY contributor is deprecated,
      // reporting the lexicographically smallest deprecated sequence so it is
      // deterministic (FOLD_PLACEMENT.md 4).
      //
      // The COUNTER is separate and runs over pendingOutputs, one entry per
      // asserted output, so a sequence asserting twice in a step counts twice.
      // That preserves the pre-move count exactly, which is what 4 intended;
      // counting over the deduplicated sequenceIds instead would have quietly
      // reduced ces_deprecated_fires_total for any machine whose deprecated
      // sequence asserts more than once (amendment A4 — LSP read it this way,
      // C++ and Scala changed to match).
      for (const auto& po : result.pendingOutputs) {
        for (const auto& seq : machineIt->second.all_sequences()) {
          if (seq.id != po.sequenceId || !seq.is_deprecated()) continue;
          coverage.record_deprecated_fire(op.machineId, machineIt->second.name, po.sequenceId,
                                          seq.replacedBy);
          break;
        }
      }
      // The mark itself collapses to one, over the sorted deduplicated set.
      for (const auto& sequenceId : op.sequenceIds) {
        bool marked = false;
        for (const auto& seq : machineIt->second.all_sequences()) {
          if (seq.id != sequenceId || !seq.is_deprecated()) continue;
          DeprecationMark mark;
          mark.since      = seq.deprecatedAt;
          mark.replacedBy = seq.replacedBy;
          mark.ageDays    = seq.days_since_deprecation();
          op.deprecation  = std::move(mark);
          marked = true;
          break;
        }
        if (marked) break;
      }
    }
    if (machineIt != machines.end()) noteLatched(machineIt->second, op.machineId, op.region, result.pendingOutputs);
    {
      ScopedNs _(detail, phaseTimings.mergeOpNs);
      step.mergeBatch.push_back(std::move(op));
    }
  }
  const std::vector<int> dontCareCells = apply_output_latches(step, latchedWrites);

  // Canonical merge ordering — by machineName then region.offset, both
  // corpus-declared (SURFACE_SPEC.md, "Merge batch").
  //
  // This sorted by machineId alone and called it total. Total it is, within one
  // runtime; the same key on three runtimes it is not. `machineId` is minted per
  // runtime for any machine the corpus does not declare an id for, so the same
  // operations came back permuted — four of the five reproduced disagreements in
  // domain:digital-logic were this, with region, values, provenance and
  // sequenceIds identical on all three (RealityEngine_CI#374).
  //
  // RealityEngine_CI#270 had already rejected id-based ordering for the
  // engine-process join, in these words: "a minted id is per-runtime by
  // construction". It moved that join to machineName and did not reach this
  // field, which kept the key #270 had just discarded.
  //
  // region.offset breaks ties for a machine writing more than one region and is
  // corpus-declared too, so neither half of the key is minted.
  phaseTimings.mergeBuildNs += tick();
  std::sort(step.mergeBatch.begin(), step.mergeBatch.end(),
            [](const MergeOperation& a, const MergeOperation& b) {
              if (a.machineName != b.machineName) return a.machineName < b.machineName;
              return a.region.offset < b.region.offset;
            });
  // GATHER -> RESOLVE -> COMMIT (ARBITER_CONTRACT.md 2).
  //
  // The batch above is canonically sorted, which made the previous
  // apply-each-in-order loop deterministic — but determinism is not resolution.
  // On a contended cell the last operation still won, and a stable wrong answer
  // reproduces perfectly and reads as correct. Gather turns each merge operation
  // into per-cell contributions carrying the governance already resolved from
  // triggerConfig (the 4.3.1 join), resolve reduces per cell under the declared
  // rule, and commit writes exactly once per cell.
  {
    // Fan-in per cell, counted before any contribution is built.
    //
    // A cell with one contributing machine resolves to that contribution
    // whatever rule is declared, and emits no arbitration record (4.5, and the
    // size==1 short-circuit in resolve_cell). That is not the rare case: across
    // the 1328-machine corpus, 4016 of the 4446 cells any machine can ever write
    // hold exactly one contestant, and the widest fold anywhere is seven.
    //
    // The arithmetic was already free. The machinery around it was not — an
    // uncontended cell still built a Contribution with two heap-allocated
    // strings, took a red-black tree node and a per-cell vector to hold the one
    // element, and committed through a one-element Vector. Roughly five
    // allocations to store one double, for 90% of the cells written.
    //
    // Counting first is what makes the short-circuit decidable without first
    // building the thing being avoided. One pass over the batch, one flat
    // counter, no per-cell allocation.
    phaseTimings.mergeSortNs += tick();
    const int dim = space.dimension();
    std::vector<std::uint32_t> fanIn(static_cast<size_t>(std::max(dim, 0)), 0u);
    for (const auto& merge : step.mergeBatch) {
      const int n = std::min<int>(merge.region.length, static_cast<int>(merge.values.size()));
      for (int i = 0; i < n; ++i) {
        const int cell = merge.region.offset + i;
        // Out of range counts as contended so it takes the resolve path and
        // throws from the commit exactly where it always did.
        if (cell >= 0 && cell < dim) ++fanIn[static_cast<size_t>(cell)];
      }
    }

    phaseTimings.fanInNs += tick();

    osre.stepNumber = stepNumber;
    std::map<int, std::vector<Contribution>> byCell;
    for (const auto& merge : step.mergeBatch) {
      const int n = std::min<int>(merge.region.length, static_cast<int>(merge.values.size()));
      // Loop-invariant: every cell this merge writes carries the same
      // contributing set, so the join belongs outside the walk over the region
      // rather than repeated once per cell. Built lazily, so an uncontended
      // merge never pays for it at all.
      std::string cesId;
      bool cesIdBuilt = false;
      for (int i = 0; i < n; ++i) {
        const int cell   = merge.region.offset + i;
        const double val = merge.values[static_cast<size_t>(i)];
        if (cell >= 0 && cell < dim && fanIn[static_cast<size_t>(cell)] == 1) {
          // Nothing to fold. The commit is the store.
          space.set_cell(cell, val);
          if (val != 0.0) osre.nonZero.push_back({cell, val});
          continue;
        }
        Contribution c;
        c.cell           = cell;
        c.value          = val;
        c.provider       = "machine";
        c.originId       = merge.machineId;
        // The whole contributing set, comma-joined — a one-element set renders
        // as the bare sequence id, so a machine that fired one CES reaches the
        // arbiter and /api/arbitration looking exactly as it did before the fold
        // moved (FOLD_PLACEMENT.md 8). cesId is attribution here, not identity:
        // the arbiter now sees one machine contribution per cell, so it has
        // nothing left to tie-break within a machine.
        if (!cesIdBuilt) { cesId = join_ids(merge.sequenceIds); cesIdBuilt = true; }
        c.cesId          = cesId;
        // The machine contributes exactly one operation, so the index within its
        // contributions is always the first. Kept as "0" rather than emptied
        // because /api/arbitration serialises it and an emptied field would
        // change the wire for every machine in the corpus.
        c.outputVectorId = "0";
        if (merge.governance) c.ragStatusCode = merge.governance->ragStatusCode;
        byCell[c.cell].push_back(std::move(c));
      }
    }
    phaseTimings.gatherNs += tick();

    std::vector<ArbitrationRecord> records;
    const auto resolved = resolve_all(byCell, step.stepNumber, records);
    phaseTimings.resolveNs += tick();
    // OSRE(n) observation point.  The corpus's output for this step exists as
    // a single-valued vector at exactly one instant: after resolution, as it
    // is committed. Recording it here, in the same loop as the writes, is what
    // makes the entry and the space agree by construction rather than by a
    // later read that could observe a different state.
    //
    // This loop now carries only the contended cells; the uncontended ones were
    // stored above, at the same observation point, under 4.5's guarantee that
    // the result is identical either way. nonZero is sorted below, so which
    // path appended an entry cannot affect the recorded order.
    for (const auto& [cell, value] : resolved) {
      space.set_cell(cell, value);
      if (value != 0.0) osre.nonZero.push_back({cell, value});
    }
    // An unlatched cell no entry wrote at this step holds the don't-care
    // (SURFACE_SPEC "Latched and single-shot outputs", 1.6.3).
    // Once per cell: two machines presenting into one region both name it
    // (RealityEngine_CI#1108).
    std::set<int> dontCareCommitted;
    for (int cell : dontCareCells) {
      if (cell < 0 || cell >= dim || fanIn[static_cast<size_t>(cell)] != 0) continue;
      if (!dontCareCommitted.insert(cell).second) continue;
      space.set_cell(cell, kDontCareSymbol);
      osre.nonZero.push_back({cell, kDontCareSymbol});
    }
    apply_failsafe_on_commit(stepNumber, osre);
    osre.length = space.dimension();
    std::sort(osre.nonZero.begin(), osre.nonZero.end(),
              [](const TrajectoryCell& a, const TrajectoryCell& b) { return a.index < b.index; });
    step.arbitration = std::move(records);
  }
  tick_step_phase(2);  // B3: OSRE resolved
  // Phase 4 — apply compose/meta-CES event-bus subscriptions, latching
  // 1.0 bits at the offsets every subscriber asked for.  These writes
  // make producer "fired" signals visible to meta-machines on the next step.
  phaseTimings.commitNs += tick();

  step.eventBus = apply_event_bus(stepFirings);
  phaseTimings.eventBusNs += tick();
  step.perceptualSpace = space.vector();
  phaseTimings.spaceCopyNs += tick();
  for (const auto& [id, msr] : step.machineResults) {
    step.activeRegions.push_back({msr.inputRegion.offset, msr.inputRegion.length, id, "input"});
    if (msr.outputRegion) step.activeRegions.push_back({msr.outputRegion->offset, msr.outputRegion->length, id, "output"});
  }
  // Canonical ordering — offset, length, machineId, type (SURFACE_SPEC.md,
  // "Active regions"). The regions are built by walking machineResults, and
  // each runtime walks its own map in its own order: all three reported the
  // same fifteen regions in three different orders (#197). Because no two
  // agreed byte-for-byte, the clustering in the universal-vectors stage never
  // found a majority and every divergence there reported as "runtimes split
  // evenly" whatever the engines had actually done.
  //
  // machineId is in the key so the order is total. offset+length+type alone is
  // not: two machines may share a region, which is precisely the contended
  // case the arbiter exists for.
  std::sort(step.activeRegions.begin(), step.activeRegions.end(),
            [](const ActiveRegion& a, const ActiveRegion& b) {
              if (a.offset != b.offset) return a.offset < b.offset;
              if (a.length != b.length) return a.length < b.length;
              if (a.machineId != b.machineId) return a.machineId < b.machineId;
              return a.type < b.type;
            });
  phaseTimings.activeRegionsNs += tick();
  phaseTimings.steps += 1;

  lastArbitration = step.arbitration;
  committingStep = &step;
  record_trajectory(std::move(isre), std::move(osre));
  committingStep = nullptr;
  return step;
}
void PerceptualSpaceRuntime::record_trajectory(TrajectoryEntry isre, TrajectoryEntry osre) {
  const long committed = isre.stepNumber;
  isreHistory.push_back(std::move(isre));
  osreHistory.push_back(std::move(osre));
  // Trim the oldest, keeping ascending order intact.
  if (isreHistory.size() > maxTrajectory)
    isreHistory.erase(isreHistory.begin(), isreHistory.begin() + static_cast<long>(isreHistory.size() - maxTrajectory));
  if (osreHistory.size() > maxTrajectory)
    osreHistory.erase(osreHistory.begin(), osreHistory.begin() + static_cast<long>(osreHistory.size() - maxTrajectory));
  tick_step_phase(3);  // B4: pair committed
  // The pair is committed: the step's completion point (RealityEngine_CI#375).
  if (onStepCommitted) onStepCommitted(committed);
  tick_step_phase(4);  // B5: completion published
  if (stepPhaseActive) {
    phaseTimings.stepDetailSteps += 1;
    stepPhaseActive = false;
  }
}
void PerceptualSpaceRuntime::tick_step_phase(int phase) {
  if (!stepPhaseActive) return;
  const auto now = std::chrono::steady_clock::now();
  phaseTimings.stepPhaseNs[phase] += static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now - stepPhaseMark).count());
  stepPhaseMark = now;
}
void PerceptualSpaceRuntime::rebuild_edge_cache() const {
  // Canonical order — by machine name, then id — the same order
  // machine_graph_data() already gives `nodes`.
  //
  // This walked `machines` directly, which is a std::map keyed by id, so edges
  // came out in id order while nodes came out in name order: one payload
  // carrying an ordered array beside an unordered one. LSP and Scala both
  // order edges canonically, so GET /api/machine-graph diverged three ways at
  // *identical* byte length — the same six edges permuted, 133,474 bytes on
  // every runtime (RealityEngine_CI#349).
  //
  // Ids are generated per runtime, so ordering by them was never portable;
  // that is the same reason all_sequences() and machines_in_canonical_order()
  // sort by name. An unsorted answer presents the same set three ways and no
  // comparison can find a majority (RealityEngine_CI#197).
  cachedEdges.clear();
  const std::vector<Machine> ordered = machines_in_canonical_order(machines);
  for (const auto& sm : ordered) {
    if (!sm.perceptualMapping) continue;
    const auto& so = sm.perceptualMapping->output;
    int send = so.offset + so.length;
    for (const auto& tm : ordered) {
      if (sm.id == tm.id || !tm.perceptualMapping) continue;
      const auto& ti = tm.perceptualMapping->input;
      int tend = ti.offset + ti.length;
      if (!(send <= ti.offset || so.offset >= tend))
        cachedEdges.push_back(Json::Object{{"source", sm.id}, {"target", tm.id},
            {"sourceRegion", to_json(so)}, {"targetRegion", to_json(ti)}, {"overlap", true}});
    }
  }
  edgesDirty = false;
}

Json PerceptualSpaceRuntime::machine_graph_data() const {
  Json::Array nodes;
  for (const auto& m : machines_in_canonical_order(machines)) {
    if (!m.perceptualMapping) continue;
    const auto& mapping = *m.perceptualMapping;
    nodes.push_back(Json::Object{{"id", m.id}, {"name", m.name}, {"description", m.description},
        {"inputMapping", to_json(mapping.input)}, {"outputMapping", to_json(mapping.output)},
        {"metadata", m.metadata}});
  }
  if (edgesDirty) rebuild_edge_cache();
  return Json::Object{{"nodes", nodes}, {"edges", cachedEdges},
      {"perceptualSpaceDimension", static_cast<double>(space.dimension())}};
}
Json PerceptualSpaceRuntime::state_json() const {
  Json::Array machineJson;
  for (const auto& m : machines_in_canonical_order(machines)) machineJson.push_back(m.to_json());
  return Json::Object{{"state", Json::Object{{"perceptualSpace", json::numbers(space.vector())}, {"currentStep", static_cast<double>(currentStep)}, {"isRunning", running}, {"machines", machineJson}}}};
}
std::vector<SimulationStep> PerceptualSpaceRuntime::history() const { return steps; }
void PerceptualSpaceRuntime::set_history_limit(size_t limit) {
  maxHistory = limit;
  if (steps.size() > maxHistory) steps.resize(maxHistory);
}
size_t PerceptualSpaceRuntime::history_limit() const { return maxHistory; }
std::vector<TrajectoryEntry> PerceptualSpaceRuntime::osre_history() const { return osreHistory; }
std::vector<TrajectoryEntry> PerceptualSpaceRuntime::isre_history() const { return isreHistory; }

std::set<std::string> PerceptualSpaceRuntime::restore_active_lists(
    const std::set<std::string>& machineNames,
    const std::map<std::string, std::vector<RestoreEntry>>& byMachine) {
  std::set<std::string> found;
  // A restore replaces the scoped machines' held output cells, as it replaces
  // their active lists: cleared here, re-instantiated from the snapshot's
  // `heldAfter` by restore_held (SURFACE_SPEC 1.6.3; RealityEngine_CI#1108).
  for (auto it = heldOutputs.begin(); it != heldOutputs.end();)
    it = machineNames.count(it->second.machineName) ? heldOutputs.erase(it) : std::next(it);
  for (auto& [_, m] : machines) {
    if (!machineNames.count(m.name)) continue;
    found.insert(m.name);
    for (auto& [__, seq] : m.sequences_for_restore())
      for (auto& [___, ev] : seq.events_for_restore()) { ev.clear_active(); ev.clear_was_just_matched(); }
    auto it = byMachine.find(m.name);
    if (it == byMachine.end()) continue;
    for (const auto& e : it->second) {
      auto s = m.sequences_for_restore().find(e.sequence);
      if (s == m.sequences_for_restore().end()) continue;
      if (RealityEvent* ev = s->second.event_for_restore(e.event)) {
        ev->set_active();
        if (e.justMatched) ev->set_was_just_matched();
      }
    }
  }
  return found;
}

void PerceptualSpaceRuntime::restore_history(std::vector<TrajectoryEntry> isre, std::vector<TrajectoryEntry> osre,
                                             int lastStep) {
  isreHistory = std::move(isre);
  osreHistory = std::move(osre);
  steps.clear();
  lastArbitration.clear();
  immediateStepCount = lastStep + 1;
}
const std::vector<ArbitrationRecord>& PerceptualSpaceRuntime::last_arbitration() const { return lastArbitration; }
void PerceptualSpaceRuntime::set_trajectory_limit(size_t limit) {
  maxTrajectory = limit;
  if (isreHistory.size() > maxTrajectory)
    isreHistory.erase(isreHistory.begin(), isreHistory.begin() + static_cast<long>(isreHistory.size() - maxTrajectory));
  if (osreHistory.size() > maxTrajectory)
    osreHistory.erase(osreHistory.begin(), osreHistory.begin() + static_cast<long>(osreHistory.size() - maxTrajectory));
}
size_t PerceptualSpaceRuntime::trajectory_limit() const { return maxTrajectory; }
PerceptualSpace& PerceptualSpaceRuntime::perceptual_space() { return space; }
int PerceptualSpaceRuntime::current_step() const { return currentStep; }
bool PerceptualSpaceRuntime::is_running() const { return running; }
bool PerceptualSpaceRuntime::is_configured() const { return configured; }
long PerceptualSpaceRuntime::step_delay_ms() const { return configuredStepDelayMs; }

PerceptionEngine::PerceptionEngine(int vectorDimension)
  : dimension(vectorDimension), persistentVector(static_cast<size_t>(vectorDimension), 0.0) {}

void PerceptionEngine::ensure_capacity(int requiredEnd, const std::string& context) {
  if (requiredEnd <= dimension) return;
  const int previous = dimension;
  persistentVector.resize(static_cast<size_t>(requiredEnd), 0.0);
  dimension = requiredEnd;
  std::cerr << "[PerceptionEngine] perceptionDimension grew " << previous << " -> " << requiredEnd
            << " for " << context << std::endl;
}

// Whether a sensor source is holding a value the assembler would actually
// write — the same window source_values() applies. add_source() and reset()
// report through this predicate rather than restating it, so the `active` flag
// on GET /api/sources and the contribution to the assembled vector cannot
// disagree about the same sensor (RealityEngine_CPP#41).
//
// `now` is a parameter rather than a call inside: reset() validates every
// source against a single clock reading, so two sensors with identical
// lastUpdated and ttlMs cannot land on opposite sides of the window because
// the loop crossed a millisecond boundary between them.
static bool sensor_value_is_live(const SourceConfig& s, long long now) {
  return s.lastUpdated.has_value() && now - *s.lastUpdated <= s.ttlMs;
}

// The activity a read reports, for every read (RealityEngine_CI#175):
//
//     reported_active = stored_active AND validated_active(kind)
//
// Expiry is continuous, not an event that happens at reset. reset() computes
// the same validation and stores it, but between two resets a sensor's TTL can
// lapse at any moment, and the flag reported by GET /api/sources or GET
// /api/state has to lapse with it rather than wait for the next reset to
// notice. LSP has always reported the conjunction from `source-json`; this is
// the runtimes converging on it.
//
// Both conjuncts carry weight, and neither is redundant:
//
//   * stored_active keeps an explicitly paused source reading inactive, and
//     preserves the ingress invariant from #41 — a sensor that has never been
//     fed has stored_active = false and cannot be talked into activity by a
//     validation pass.
//   * validated_active stops a stale stored flag being advertised as live.
//
// Validation can only ever take activity away, never grant it, which is why
// this is a conjunction and not a recomputation.
//
// `now` is a parameter for the same reason it is on sensor_value_is_live: a
// serialization pass validates every source against one clock reading, so two
// sensors with identical lastUpdated and ttlMs cannot serialize differently
// because the loop crossed a millisecond boundary between them.
static bool source_reported_active(const SourceConfig& s, long long now) {
  if (!s.active) return false;
  // sensor — holds a value inside its TTL.
  if (s.kind == "sensor") return sensor_value_is_live(s, now);
  // test — has an interned sequence to supply from.
  if (s.kind == "test") return !s.inputs.empty();
  // simulated — always generates a value.
  return true;
}

bool PerceptionEngine::reconcile_expired_source(const std::string& id, const Json& expected) {
  auto it = sources.find(id);
  if (it == sources.end() || !expected.is_object() || expected.object().size() != 9) return false;
  const auto& s = it->second;
  if (s.kind != "sensor" || s.ttlMs <= 0 || s.region.offset < 0 || s.region.length <= 0 ||
      static_cast<long long>(s.region.offset) + s.region.length > static_cast<long long>(persistentVector.size())) return false;
  const auto actual = to_json(s);
  for (const auto* key : {"id", "sensorId", "name", "type", "origin", "ttlMs", "region", "lastUpdated", "lastValue"}) {
    auto want = expected.object().find(key), got = actual.object().find(key);
    if (want == expected.object().end() || got == actual.object().end() ||
        json::stringify(want->second) != json::stringify(got->second)) return false;
  }
  if (s.lastUpdated && *s.lastUpdated < 0) return false;
  if (s.lastUpdated ? now_ms() - *s.lastUpdated <= s.ttlMs : !s.lastValue.empty()) return false;
  for (const auto& [otherId, other] : sources) {
    if (otherId == id) continue;
    if (other.region.offset < 0 || other.region.length < 0) return false;
    if ((other.kind == "sensor" && other.sensorId == s.sensorId) ||
        (other.region.length > 0 && static_cast<long long>(other.region.offset) < static_cast<long long>(s.region.offset) + s.region.length &&
         static_cast<long long>(s.region.offset) < static_cast<long long>(other.region.offset) + other.region.length)) return false;
  }
  for (int cell = s.region.offset; cell < s.region.offset + s.region.length; ++cell)
    if (osreFold.count(cell)) return false;
  for (int cell = s.region.offset; cell < s.region.offset + s.region.length; ++cell) {
    persistentVector[cell] = 0.0;
    retiredSourceCells.insert(cell);
  }
  it->second.active = false;
  return true;
}

bool PerceptionEngine::deactivate_source(const std::string& id) {
  // Activation is earned; deactivation is not. add_source derives a sensor's
  // stored flag from value liveness and ignores the flag a caller asks for,
  // which is right for activation — no registration path may assert a sensor
  // into activity it has not earned (RealityEngine_CI#163 point 2b).
  //
  // Applied to deactivation too, it disconnected the one lever an operator has.
  // `reported_active = stored_active AND validated_active(kind)` (#175):
  // validation can only take activity away, so `stored_active` is what lets a
  // human take it away deliberately. For sensors that lever did nothing — a
  // live sensor could not be paused over HTTP at all (#43).
  //
  // The two directions are not symmetric and do not need the same rule.
  // Clearing the flag asserts nothing about ingress: the source keeps its
  // value, keeps its TTL, and the next value re-earns activity through
  // update_sensor_value. It says only "do not use this right now".
  auto it = sources.find(id);
  if (it == sources.end()) return false;
  it->second.active = false;
  return true;
}
SourceConfig PerceptionEngine::add_source(SourceConfig source) {
  if (source.id.empty()) source.id = make_id("source");
  // An integration source's activity is always traceable to an ingress event.
  // Registration declares it — completely, and inactive (RealityEngine_CI#163
  // point 2a); activity is earned by the first value (point 2b). So no
  // registration path may originate activity for a sensor, and the flag it
  // asks for is not consulted: it is derived from whether a value is actually
  // in hand and inside its TTL.
  //
  // Enforced here because every construction path funnels through add_source —
  // the localAI sensor specs, the MQTT bridge's auto-provision, the
  // signal/HealthKit/CareKit/completion ingest paths, POST /api/sources and
  // PATCH /api/sources/:id. Several of those used to hand in `active = true`
  // inline at registration, which advertised a sensor that had never reported
  // as live. The ingest paths that construct a source while delivering a value
  // still come out active, because they set lastValue/lastUpdated first and so
  // satisfy the predicate.
  // Every kind is evaluated here, not just sensor (RealityEngine_CI#358, settled
  // in SURFACE_SPEC.md "Already-settled instances" 2026-09-12). The point-3
  // rules are *the* activity rules, evaluated wherever activity is computed, and
  // a test source's term — it has an interned sequence to supply from — is
  // answerable the moment the source is declared. Leaving test and simulated to
  // the first reset made registration and reset disagree about the same
  // unchanged state.
  //
  // Point 2(a)'s "declares ... inactive" is scoped to integration sources,
  // matching 2(b)'s "a source from an integration", so the sensor term below is
  // unchanged: no registration path may originate a sensor's activity.
  if (source.kind == "sensor") {
    source.active = sensor_value_is_live(source, now_ms());
  } else if (source.kind == "test") {
    source.active = !source.inputs.empty();
  } else {
    source.active = true;
  }
  // Ownership isolation (AAUTH-16): foreign-origin and locally owned sources
  // (or sources from distinct foreign instances) never merge or overwrite each
  // other even if addressed by the same id.
  if (auto prev = sources.find(source.id); prev != sources.end()) {
    if (prev->second.foreignOrigin != source.foreignOrigin ||
        prev->second.originInstance != source.originInstance) {
      throw std::invalid_argument(
        "source_ownership_conflict: foreign-origin and locally owned sources cannot merge or overwrite");
    }
  }
  // Activation instant (ARBITER_CONTRACT.md §4.4b). A source that was already
  // active and stays active — a PATCH, a re-registration — keeps its claim; any
  // other registration is a new activation, stamped with the current transition.
  {
    auto prev = sources.find(source.id);
    const bool continuing = prev != sources.end() && prev->second.active && source.active;
    source.activatedAt = continuing ? prev->second.activatedAt : globalStep;
  }
  // Grow to cover the source's region.  Without this the source is stored,
  // counted and returned by /api/pe/sources, then silently dropped by
  // assemble_vector — machines whose perceptualMapping.input starts past the
  // configured dimension never receive input at all.
  ensure_capacity(source.region.offset + source.region.length,
                  "source '" + source.name + "' region [" +
                    std::to_string(source.region.offset) + "," +
                    std::to_string(source.region.offset + source.region.length) + ")");
  sources[source.id] = source;
  testStep[source.id] = 0;
  if (source.pattern == SimPattern::RandomWalk) walkState[source.id] = Vector(static_cast<size_t>(source.region.length), source.dcOffset);
  return source;
}

std::optional<SourceConfig> PerceptionEngine::register_a2a_ingress_source(const Json& values,
                                                                          const Json& ext,
                                                                          const std::string& originInstance,
                                                                          bool foreignOrigin) {
  if (!values.is_object()) return std::nullopt;
  Vector nums;
  for (const auto& [_, v] : values.object()) {
    if (v.is_number() && !v.is_bool()) {
      nums.push_back(v.as_number());
    } else if (v.is_array()) {
      for (const auto& el : v.array()) {
        if (el.is_number() && !el.is_bool()) nums.push_back(el.as_number());
      }
    }
  }
  if (nums.empty()) return std::nullopt;

  auto pick_str = [](const Json& obj, const std::string& key) -> std::string {
    if (!obj.is_object()) return "";
    const Json& v = obj.at(key);
    return v.is_string() ? v.as_string() : "";
  };
  const Json& extDispatch = ext.is_object() ? ext.at("dispatch") : Json(nullptr);
  const Json& extFrame = ext.is_object() ? ext.at("frame") : Json(nullptr);
  std::string baseId = pick_str(extDispatch, "sensorId");
  if (baseId.empty()) baseId = pick_str(extFrame, "assetId");
  if (baseId.empty()) baseId = pick_str(extDispatch, "dispatchId");
  if (baseId.empty()) baseId = "a2a-ingress";

  RegionMapping region{0, static_cast<int>(nums.size())};
  const Json& regObj = (extDispatch.is_object() && extDispatch.at("region").is_object())
    ? extDispatch.at("region")
    : (extFrame.is_object() && extFrame.at("region").is_object() ? extFrame.at("region") : Json(nullptr));
  if (regObj.is_object()) {
    const int off = static_cast<int>(regObj.at("offset").as_number(0.0));
    const int len = static_cast<int>(regObj.at("length").as_number(0.0));
    if (off >= 0 && len > 0) region = RegionMapping{off, len};
  }
  long ttlMs = 30000;
  if (extDispatch.is_object() && extDispatch.at("ttlMs").is_number()) {
    const long t = static_cast<long>(extDispatch.at("ttlMs").as_number());
    if (t > 0) ttlMs = t;
  }

  SourceConfig src;
  src.kind = "sensor";
  src.region = region;
  src.lastValue = nums;
  src.lastUpdated = now_ms();
  src.ttlMs = ttlMs;
  src.causedBy = currentRequestClock;

  if (foreignOrigin && !originInstance.empty()) {
    std::string originUuid = originInstance;
    const std::string prefix = "urn:uuid:";
    if (originUuid.size() > prefix.size()) {
      std::string head = originUuid.substr(0, prefix.size());
      std::transform(head.begin(), head.end(), head.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (head == prefix) originUuid = originUuid.substr(prefix.size());
    }
    std::transform(originUuid.begin(), originUuid.end(), originUuid.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string scoped = "foreign:" + originUuid + ":" + baseId;
    src.id = scoped;
    src.sensorId = scoped;
    src.name = scoped;
    src.origin = "a2a.foreign." + originUuid;
    src.originInstance = "urn:uuid:" + originUuid;
    src.foreignOrigin = true;
  } else {
    src.id = baseId;
    src.sensorId = baseId;
    src.name = "a2a:" + baseId;
    src.origin = "a2a";
    src.originInstance.clear();
    src.foreignOrigin = false;
  }
  return add_source(src);
}
bool PerceptionEngine::remove_source(const std::string& id) { testStep.erase(id); walkState.erase(id); contentionCounters.erase(id); return sources.erase(id) > 0; }
std::optional<SourceConfig> PerceptionEngine::get_source(const std::string& id) const {
  auto it = sources.find(id);
  if (it == sources.end()) return std::nullopt;
  return it->second;
}
std::vector<SourceConfig> PerceptionEngine::get_sources() const {
  // Canonical order: (name, id).  The map is keyed by id and ids are generated
  // per runtime, so every PE listed sources differently — C++ by id, Scala and
  // LSP by hash order, TypeScript by insertion order.  Four engines, four
  // orderings, on an endpoint under byte comparison.
  std::vector<SourceConfig> out;
  for (const auto& [_, s] : sources) out.push_back(s);
  std::sort(out.begin(), out.end(), [](const SourceConfig& a, const SourceConfig& b) {
    if (a.name != b.name) return a.name < b.name;
    return a.id < b.id;
  });
  return out;
}
thread_local Json currentRequestClock = nullptr;

bool PerceptionEngine::update_sensor_value(const std::string& sensorId, const Vector& values) {
  for (auto& [_, s] : sources) if (s.kind == "sensor" && s.sensorId == sensorId) {
    s.lastValue = values;
    s.lastUpdated = now_ms();
    s.causedBy = currentRequestClock;
    // A value earns activity (RealityEngine_CI#163 point 2b). Every sensor
    // ingress — POST /api/sensors/:id, POST /api/signals, the MQTT bridge, and
    // the HealthKit/CareKit/completion adapters that route through
    // ingest_signal — arrives here, so this is the one place activity has to be
    // earned. Without it, a sensor validated inactive by reset() (expired TTL)
    // would stay outside active_sources_canonical() even after a fresh reading,
    // and assemble_vector() would keep writing zeros for a sensor that is
    // currently reporting.
    if (!s.active) s.activatedAt = globalStep;  // earning activity is an activation (§4.4b)
    s.active = true;
    return true;
  }
  return false;
}
std::vector<const SourceConfig*> PerceptionEngine::active_sources_canonical() const {
  // Two machines may declare the same input region — AGX032 and AGX054 both map
  // [228:232] — and a source owns its region, so where regions overlap the last
  // writer wins. `sources` is keyed by source id, which derives from the
  // runtime-minted machine id, so walking it in key order made that winner
  // depend on a locally generated string; Scala walked a Map in hash order and
  // LSP used maphash. Three runtimes assembled different input vectors from
  // identical corpora (RealityEngine_CI corpus parity sweep, 2026-08-19).
  //
  // Sorted by (name, id) — the order already used for the listing endpoints,
  // and derived from corpus-declared names rather than minted ids.
  //
  // Preceded by a tier: the seed first, live inputs last. Interned test sources
  // are ISRESeed(n), the base every live input folds over — the same direction
  // as the OSRE->ISRE fold — so where a machine's seed and a live source share a
  // lane, the live source wins, always (owner decision, 2026-10-02,
  // RealityEngine_CPP#146). Without the tier the winner was decided by name:
  // "HealthKit Vitals Monitor / 2 sequences" sorted after "HealthKit Blood
  // Pressure" and replayed [0,0,0,0] over a live reading on [4320:4324].
  //
  // Within a tier the incumbent writer keeps the cell (ARBITER_CONTRACT.md
  // §4.4b, owner decision 2026-10-02): two sources on one cell in one
  // transition violates the single transition time constraint, and the source
  // that has held the cell longest — earliest activation instant — wins. Equal
  // instants, every seed interned at boot among them, fall back to canonical
  // (name, id), first in that order winning. Composition is last-writer-wins,
  // so the tier is written newest first and in descending (name, id): the
  // incumbent lands last. Before this, ascending (name, id) made the *last*
  // name win, which let a newcomer displace a writer silently.
  std::vector<const SourceConfig*> active;
  active.reserve(sources.size());
  for (const auto& [_, s] : sources) if (s.active) active.push_back(&s);
  std::sort(active.begin(), active.end(),
            [](const SourceConfig* a, const SourceConfig* b) {
              const bool aLive = a->kind != "test", bLive = b->kind != "test";
              if (aLive != bLive) return !aLive;  // seed tier sorts first
              if (a->activatedAt != b->activatedAt) return a->activatedAt > b->activatedAt;  // newest first
              if (a->name != b->name) return a->name > b->name;
              return a->id > b->id;
            });
  return active;
}
static SourceRef source_ref(const SourceConfig& s) {
  return SourceRef{s.id, s.name, s.kind, s.activatedAt};
}
std::vector<ContendedCell> PerceptionEngine::source_contention() const {
  // The writers of each cell, in composition order, exactly as assemble_vector
  // writes them — so the last writer recorded is the value that lands.
  std::map<int, std::vector<const SourceConfig*>> writers;
  const int size = static_cast<int>(persistentVector.size());
  for (const SourceConfig* sp : active_sources_canonical()) {
    const auto vals = source_values(*sp);
    for (int i = 0; i < sp->region.length && i < static_cast<int>(vals.size()); ++i) {
      const int cell = sp->region.offset + i;
      if (cell < 0 || cell >= size) continue;
      writers[cell].push_back(sp);
    }
  }
  std::vector<ContendedCell> out;
  for (const auto& [cell, ws] : writers) {
    if (ws.size() < 2) continue;
    const SourceConfig* winner = ws.back();
    const bool winnerLive = winner->kind != "test";
    std::vector<const SourceConfig*> lost(ws.begin(), ws.end() - 1);
    std::sort(lost.begin(), lost.end(), [](const SourceConfig* a, const SourceConfig* b) {
      if (a->name != b->name) return a->name < b->name;
      return a->id < b->id;
    });
    ContendedCell c;
    c.cell = cell;
    c.winner = source_ref(*winner);
    bool sameTier = false;
    for (const SourceConfig* l : lost) {
      c.suppressed.push_back(source_ref(*l));
      if ((l->kind != "test") == winnerLive) sameTier = true;
    }
    c.resolution = sameTier ? "incumbent" : "live-over-seed";
    out.push_back(std::move(c));
  }
  return out;
}
void PerceptionEngine::record_contention() {
  lastContention = source_contention();
  lastContentionTransition = globalStep;
  lastFolds.clear();
  assemble_vector(&lastFolds);
  std::set<std::string> contended, lost;
  // A fold counts toward its source's `contended`, and toward `suppressed`
  // when the OSRE side was kept (§4.4b, CI#525).
  for (const auto& f : lastFolds) {
    contended.insert(f.source.id);
    if (f.kept == "osre") lost.insert(f.source.id);
  }
  for (const auto& c : lastContention) {
    contended.insert(c.winner.id);
    for (const auto& l : c.suppressed) { contended.insert(l.id); lost.insert(l.id); }
  }
  for (const auto& id : contended) {
    auto& counter = contentionCounters[id];
    ++counter.contended;
    if (lost.count(id)) ++counter.suppressed;
  }
}
static Json source_ref_json(const SourceRef& r) {
  return Json::Object{{"id", r.id}, {"name", r.name}, {"kind", r.kind},
                      {"activatedAt", static_cast<double>(r.activatedAt)}};
}
Json PerceptionEngine::contention_json() const {
  Json::Array cells;
  for (const auto& c : lastContention) {
    Json::Array suppressed;
    for (const auto& l : c.suppressed) suppressed.push_back(source_ref_json(l));
    cells.push_back(Json::Object{{"cell", static_cast<double>(c.cell)}, {"resolution", c.resolution},
                                 {"winner", source_ref_json(c.winner)}, {"suppressed", suppressed}});
  }
  Json::Array counters;
  for (const auto& s : get_sources()) {  // canonical (name, id)
    auto it = contentionCounters.find(s.id);
    if (it == contentionCounters.end()) continue;
    counters.push_back(Json::Object{{"id", s.id}, {"name", s.name},
                                    {"contended", static_cast<double>(it->second.contended)},
                                    {"suppressed", static_cast<double>(it->second.suppressed)}});
  }
  Json::Array folds;
  for (const auto& f : lastFolds) {
    Json::Object o{{"cell", static_cast<double>(f.cell)}, {"resolution", f.resolution}};
    if (!f.rule.empty()) o["rule"] = f.rule;
    if (!f.op.empty()) o["operator"] = f.op;
    if (!f.declaredRule.empty()) o["declaredRule"] = f.declaredRule;
    if (!f.review.empty()) o["review"] = f.review;
    o["osre"] = Json::Object{{"machine", f.machine}, {"provider", "machine"}, {"value", f.osreValue}};
    o["source"] = Json::Object{{"id", f.source.id}, {"name", f.source.name}, {"kind", f.source.kind},
                               {"provider", f.provider}, {"value", f.sourceValue}};
    o["resolved"] = f.resolved;
    o["kept"] = f.kept;
    folds.push_back(std::move(o));
  }
  return Json::Object{{"transition", static_cast<double>(lastContentionTransition)},
                      {"cells", cells}, {"folds", folds}, {"counters", counters}};
}
double fold_unit_interval(const std::string& t, double s, double o) {
  // The multi-valued form of each declared operator over [0..1], chain top 1.
  // The PE meets LLM-provided values in [0..1], so a Boolean gate's first-order
  // form, which would collapse them to 0 or 1, is not used here.
  if (t == "and" || t == "meet" || t == "discrete-median") return std::min(s, o);
  if (t == "strong-disjunction") return std::min(1.0, s + o);
  if (t == "strong-conjunction") return std::max(0.0, s + o - 1.0);
  if (t == "xor") return std::max(std::min(s, 1.0 - o), std::min(1.0 - s, o));
  if (t == "nor") return 1.0 - std::max(s, o);
  if (t == "nand") return 1.0 - std::min(s, o);
  return std::max(s, o);  // or, join, and anything unrecognised
}
void PerceptionEngine::set_osre_fold(std::map<int, OsreFoldCell> cells) { osreFold = std::move(cells); }
void PerceptionEngine::set_osre_fold_ops(const std::map<int, std::string>& cells) {
  osreFold.clear();
  for (const auto& [cell, t] : cells) osreFold[cell] = OsreFoldCell{"", t};
}
std::string source_provider(const SourceConfig& source) {
  std::string origin = source.origin;
  std::transform(origin.begin(), origin.end(), origin.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  const std::string head = origin.substr(0, origin.find('.'));
  if (head.empty() || head == "signal")
    return (source.kind == "test" || source.kind == "simulated") ? "synthetic" : "sensor";
  if (head == "openclaw") return "acp";
  if (head == "ollama" || head == "localaistack") return "localai";
  return head;  // an unregistered provider ranks as generated (determinism_of)
}
namespace {
// A provider's rank under a declared entry: its providerRanks value, else its
// determinism class -- the arbiter's own ranking.
int fold_provider_rank(const std::string& provider, const ArbitrationEntry& entry) {
  auto it = entry.providerRanks.find(provider);
  return it != entry.providerRanks.end() ? it->second : determinism_rank(determinism_of(provider));
}
}  // namespace
std::vector<PerceptionEngine::CompositionCell> PerceptionEngine::composition() const {
  // The writers assemble_vector found: the last writer in composition order.
  const size_t n = persistentVector.size();
  std::vector<const SourceConfig*> writer(n, nullptr);
  for (const SourceConfig* sp : active_sources_canonical()) {
    const SourceConfig& s = *sp;
    auto vals = source_values(s);
    for (int i = 0; i < s.region.length && i < static_cast<int>(vals.size()) && s.region.offset + i < static_cast<int>(n); ++i) {
      if (s.region.offset + i < 0) continue;
      writer[static_cast<size_t>(s.region.offset + i)] = sp;
    }
  }
  std::map<int, std::string> kept;
  for (const auto& f : lastFolds) kept[f.cell] = f.kept;
  std::vector<CompositionCell> out;
  for (size_t c = 0; c < n; ++c) {
    const int cell = static_cast<int>(c);
    const bool osreCell = osreFold.count(cell) > 0;
    if (writer[c]) {
      auto k = kept.find(cell);
      if (osreCell && k != kept.end() && k->second == "osre") {
        out.push_back({cell, true, "", "", "", nullptr});
      } else {
        const SourceConfig& s = *writer[c];
        out.push_back({cell, false, s.id, s.kind, s.origin, s.causedBy});
      }
    } else if (osreCell) {
      out.push_back({cell, true, "", "", "", nullptr});
    }
  }
  return out;
}

Vector PerceptionEngine::assemble_vector(std::vector<FoldRecord>* folds) const {
  Vector out = persistentVector;
  // Fence a late pre-retirement RE reply. Live Sources still compose normally;
  // a cell subsequently written by an OSRE owner keeps that owner's value.
  for (int cell : retiredSourceCells)
    if (cell >= 0 && cell < static_cast<int>(out.size()) && !osreFold.count(cell)) out[cell] = 0.0;
  // Which cells a source wrote this instant: only those are folded with the
  // OSRE term; a cell only the OSRE holds keeps its value. `writer` is the
  // source whose value landed -- the last writer in composition order.
  std::vector<char> sourceWrote(out.size(), 0);
  std::vector<const SourceConfig*> writer(out.size(), nullptr);
  for (const SourceConfig* sp : active_sources_canonical()) {
    const SourceConfig& s = *sp;
    auto vals = source_values(s);
    const int end = s.region.offset + s.region.length;
    // With growth in place this is unreachable, but a region that still does
    // not fit must say so rather than vanish.
    if (s.region.offset < 0 || end > static_cast<int>(out.size())) {
      std::cerr << "[PerceptionEngine] source '" << s.name << "' region ["
                << s.region.offset << "," << end << ") exceeds perceptionDimension "
                << out.size() << " — region not written (machineId=" << s.machineId
                << ", sourceId=" << s.id << ")" << std::endl;
    }
    for (int i = 0; i < s.region.length && i < static_cast<int>(vals.size()) && s.region.offset + i < static_cast<int>(out.size()); ++i) {
      if (s.region.offset + i < 0) continue;
      out[static_cast<size_t>(s.region.offset + i)] = std::clamp(vals[static_cast<size_t>(i)], 0.0, 1.0);
      sourceWrote[static_cast<size_t>(s.region.offset + i)] = 1;
      writer[static_cast<size_t>(s.region.offset + i)] = sp;
    }
  }
  // A don't-care the RE committed (SURFACE_SPEC 1.6.3) never reaches the
  // ISRE: a cell no source wrote presents 0, the value of a cell nothing
  // asserts (1.6.2).
  for (size_t c = 0; c < out.size(); ++c)
    if (out[c] == kDontCareSymbol && !sourceWrote[c]) out[c] = 0.0;
  // A source on an OSRE cell is folded with the OSRE value rather than
  // replacing it: by the cell's declared arbitration rule where the registry
  // declares one -- PRECEDENCE takes the higher-ranked provider's value whole,
  // so a deterministic machine beats a generated source at any value
  // (criterion 5a) -- and otherwise by the writing machine's operator
  // (ARBITER_CONTRACT.md §4.4b, amended 2026-10-04, RealityEngine_CI#525).
  for (const auto& [cell, fold] : osreFold) {
    if (cell < 0 || cell >= static_cast<int>(out.size()) || !sourceWrote[static_cast<size_t>(cell)]) continue;
    const size_t c = static_cast<size_t>(cell);
    const double s = out[c];
    const double o = persistentVector[c];
    // A don't-care OSRE cell abstains: the source's value stands (1.6.3).
    if (o == kDontCareSymbol) continue;
    const SourceConfig& src = *writer[c];
    const std::string provider = source_provider(src);
    const ArbitrationEntry* entry = ArbitrationRegistry::instance().entry_for(cell);
    bool byRule = false;
    bool osreWins = false;
    // The declared rule applies only to a provider the cell names. An unnamed
    // provider keeps T_M and is flagged for review: it is either ranked
    // explicitly or placed in the unnamed-provider trustability ranking, never
    // overridden by default (owner decision 2026-10-04, CI#525).
    const bool named = entry && entry->providerRanks.count(provider) > 0;
    if (entry && entry->rule == "PRECEDENCE" && named) {
      const int osreRank = fold_provider_rank("machine", *entry);
      const int sourceRank = fold_provider_rank(provider, *entry);
      byRule = osreRank != sourceRank;
      osreWins = osreRank > sourceRank;
    }
    const double resolved = byRule ? (osreWins ? o : s) : fold_unit_interval(fold.transformation, s, o);
    out[c] = std::clamp(resolved, 0.0, 1.0);
    if (!folds) continue;
    FoldRecord r;
    r.cell = cell;
    r.machine = fold.machine;
    r.osreValue = o;
    r.source = SourceRef{src.id, src.name, src.kind, src.activatedAt};
    r.provider = provider;
    r.sourceValue = s;
    r.resolved = resolved;
    if (byRule) {
      r.resolution = "declared-rule";
      r.rule = entry->rule;
      r.kept = osreWins ? "osre" : "source";
    } else {
      r.resolution = "osre-fold";
      r.op = fold.transformation;
      if (entry) r.declaredRule = entry->rule;
      if (entry && !named) r.review = "provider-unranked";
      r.kept = (resolved == o && resolved == s) ? "both" : resolved == o ? "osre" : resolved == s ? "source" : "combined";
    }
    folds->push_back(std::move(r));
  }
  return out;
}
void PerceptionEngine::clear_clone_block(int offset) {
  for (int i=offset; i<offset+64; ++i) {
    if (static_cast<size_t>(i)<persistentVector.size()) persistentVector[i]=0.;
    osreFold.erase(i);
  }
}

void PerceptionEngine::update_from_perceptual_space(const Vector& values) {
  // The RE grows its perceptual space to fit every loaded machine's mapping,
  // so it may hand back a vector larger than ours.  Adopt that length instead
  // of truncating to the configured default.
  ensure_capacity(static_cast<int>(values.size()), "perceptual space returned by the Reality Engine");
  persistentVector.assign(static_cast<size_t>(dimension), 0.0);
  for (size_t i = 0; i < persistentVector.size() && i < values.size(); ++i) persistentVector[i] = values[i];
}
void PerceptionEngine::advance() {
  ++globalStep;
  for (auto& [id, s] : sources) {
    if (!s.active) continue;
    if (s.kind == "test") {
      int next = testStep[id] + 1;
      if (next >= static_cast<int>(s.inputs.size())) {
        if (s.loop) testStep[id] = 0;
        else { s.active = false; testStep[id] = 0; }
      } else testStep[id] = next;
    } else if (s.pattern == SimPattern::RandomWalk) {
      auto& walk = walkState[id];
      for (double& v : walk) v = std::clamp(v + ((std::rand() / static_cast<double>(RAND_MAX)) * 2.0 - 1.0) * 0.05, 0.0, 1.0);
    }
  }
}
void PerceptionEngine::reset() {
  // Run state first: cursors, the global step and the persistent vector.
  globalStep = 0;
  persistentVector.assign(static_cast<size_t>(dimension), 0.0);
  for (auto& [id, s] : sources) {
    if (s.kind == "test") testStep[id] = 0;
    if (s.pattern == SimPattern::RandomWalk) walkState[id] = Vector(static_cast<size_t>(s.region.length), s.dcOffset);
  }
  // Then validate activity — do not assign it (RealityEngine_CI#163 point 3,
  // RealityEngine_CPP#41). This used to force `active = true` on every test
  // source and leave every other kind alone, which meant a sensor whose TTL
  // had expired before the reset was still advertised as active afterwards.
  // The assembled vector was right — an expired sensor already contributes
  // zeros — but `active` is part of the byte-compared source payload, so the
  // reported state described a source that contributes nothing as live.
  //
  // Recomputed from the rules for each kind, against the run state just
  // cleared. `lastValue` and `lastUpdated` are deliberately left in place:
  // reset rewinds the run, it does not discard what an integration has fed in,
  // and a sensor still inside its TTL stays active across a reset.
  //
  // Membership is untouched here by design — reset never adds or removes a
  // source (RealityEngine_CI#163 point 4).
  //
  // The prior flag is deliberately not consulted. An operator-deactivated
  // source is run state, not configuration, and reset clears run state — so an
  // explicit pause does not survive it. Recomputing from the rules alone is
  // also what keeps the four runtimes byte-identical on this field; a
  // "preserve if manually deactivated" special case is exactly the kind of
  // local nuance that shows up as parity drift.
  const long long validationTime = now_ms();
  for (auto& [id, s] : sources) {
    if (s.kind == "test") {
      // Rewound to step 0, so it is live exactly when it has a vector to
      // supply there. A test source with no interned inputs supplies nothing
      // and must not claim otherwise.
      s.active = !s.inputs.empty();
    } else if (s.kind == "sensor") {
      s.active = sensor_value_is_live(s, validationTime);
    } else {
      // Simulated: generates from the zeroed globalStep, so it always has a
      // value to contribute.
      s.active = true;
    }
    // A reset is a boot for the run: every source starts at instant 0, and the
    // canonical (name, id) tie-break decides contended cells (§4.4b).
    s.activatedAt = 0;
  }
  lastContention.clear();
  lastFolds.clear();
  lastContentionTransition = 0;
  contentionCounters.clear();
  // No push since the reset, so no OSRE term to fold with.
  osreFold.clear();
}
Vector PerceptionEngine::source_values(const SourceConfig& s) const {
  if (s.kind == "test") {
    auto it = testStep.find(s.id);
    int step = it == testStep.end() ? 0 : it->second;
    return step < static_cast<int>(s.inputs.size()) ? s.inputs[static_cast<size_t>(step)] : Vector(static_cast<size_t>(s.region.length), 0.0);
  }
  if (s.kind == "sensor") {
    if (!sensor_value_is_live(s, now_ms())) return Vector(static_cast<size_t>(s.region.length), 0.0);
    Vector out(static_cast<size_t>(s.region.length), 0.0);
    for (size_t i = 0; i < out.size() && i < s.lastValue.size(); ++i) out[i] = s.lastValue[i];
    return out;
  }
  Vector out;
  for (int i = 0; i < s.region.length; ++i) {
    double t = static_cast<double>(globalStep) + i * 0.1;
    double period = s.frequency > 0 ? 1.0 / s.frequency : 1.0;
    double phase = std::fmod(t / period, 1.0);
    double v = s.dcOffset;
    switch (s.pattern) {
      case SimPattern::Sine: v += s.amplitude * std::sin(2 * M_PI * phase); break;
      case SimPattern::Sawtooth: v += s.amplitude * (2 * phase - 1); break;
      case SimPattern::Square: v += s.amplitude * (phase < 0.5 ? 1.0 : -1.0); break;
      case SimPattern::LinearRamp: v += s.amplitude * phase; break;
      case SimPattern::RandomWalk: {
        auto it = walkState.find(s.id);
        v = it != walkState.end() && !it->second.empty() ? it->second.front() : s.dcOffset;
        break;
      }
      case SimPattern::GaussianNoise: v += s.amplitude * (((std::rand() / static_cast<double>(RAND_MAX)) * 2.0) - 1.0); break;
      case SimPattern::Binary: v = phase < 0.5 ? 1.0 : 0.0; break;
      case SimPattern::Constant: v = s.dcOffset; break;
    }
    out.push_back(v);
  }
  return out;
}
Json PerceptionEngine::state_json(const Json& lastPush, bool autoRunning, long autoIntervalMs) const {
  // Via get_sources() so /api/pe/state and /api/pe/sources agree on order.
  // One clock reading for the pass (RealityEngine_CI#175): two sensors with the
  // same lastUpdated and ttlMs must report the same activity in one payload.
  Json::Array srcs;
  const long long now = now_ms();
  for (const auto& s : get_sources()) srcs.push_back(to_json(s, now));
  return Json::Object{{"sources", srcs}, {"assembledVector", json::numbers(assemble_vector())}, {"globalStep", static_cast<double>(globalStep)}, {"auto", Json::Object{{"running", autoRunning}, {"intervalMs", static_cast<double>(autoIntervalMs)}}}, {"lastPush", lastPush}, {"matchAlgorithm", to_string(matchAlgorithm)}, {"perceptionDimension", static_cast<double>(dimension)}};
}

static RegionMapping parse_region(const Json& j) {
  return {static_cast<int>(j.at("offset").as_number()), static_cast<int>(j.at("length").as_number())};
}

std::vector<std::string> ces_disjoint_violations(const Json& machine) {
  std::set<std::string> bad;
  for (const auto& sj : machine.at("sequences").is_array() ? machine.at("sequences").array() : Json::Array{}) {
    std::set<std::string> own;
    for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{}) {
      const std::string id = vj.at("id").as_string();
      if (!own.insert(id).second) bad.insert(id);  // a repeated role
    }
    for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{})
      for (const auto& n : vj.at("nextEventIds").is_array() ? vj.at("nextEventIds").array() : Json::Array{})
        if (!own.count(n.as_string())) bad.insert(n.as_string());  // reaches into another CES
  }
  return {bad.begin(), bad.end()};
}

std::vector<std::string> dont_care_violations(const Json& machine) {
  std::set<std::string> bad;
  const auto isSymbol = [](const Json& v) { return v.is_number() && v.as_number() == kDontCareSymbol; };
  for (const auto& sj : machine.at("sequences").is_array() ? machine.at("sequences").array() : Json::Array{}) {
    for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{}) {
      const std::string id = vj.at("id").as_string();
      for (const auto& ej : vj.at("elements").is_array() ? vj.at("elements").array() : Json::Array{})
        if (isSymbol(ej.at("value")) && (!ej.at("threshold").is_null() || !ej.at("comparatorType").is_null()))
          bad.insert(id);
      for (const auto& oj : vj.at("outputEvents").is_array() ? vj.at("outputEvents").array() : Json::Array{})
        for (const auto& c : oj.at("vector").is_array() ? oj.at("vector").array() : Json::Array{})
          if (isSymbol(c)) bad.insert(id);
    }
  }
  return {bad.begin(), bad.end()};
}

Machine load_machine_from_json_string(const std::string& raw,
                                      std::optional<std::string> overrideId,
                                      const LoadOptions& opts) {
  Json root = json::parse(raw);
  if (!root.is_object())
    throw std::runtime_error("Machine JSON document must be a JSON object");
  if (root.object().count("machine") && !root.at("machine").is_object())
    throw std::runtime_error("Field 'machine' must be a JSON object");

  // Two accepted shapes, disambiguated by an object-valued `machine` key:
  //
  //   {"version": "1.0.0", "machine": {…}}   the corpus file envelope
  //   {"name": …, "perceptualMapping": …}    the bare Machine object
  //
  // The second is what `docs/openapi/*-re.yaml` declares for POST
  // /api/machines — `$ref: '#/components/schemas/Machine'` — and this refused
  // it in the worst available way: `root.at("machine")` on a bare body returns
  // the static null Value rather than throwing, so every field fell to its
  // default. The route then answered 200 with a machine named "unnamed"
  // carrying no sequences and no mapping, and because a machine without a
  // perceptualMapping never reaches the spaceRuntime, GET /api/machines could
  // not see it either. A caller was told a machine was created, handed a body
  // describing it, and had nothing (RealityEngine_CI#419).
  //
  // The rule is LSP's, which had it right — `src/loader.lisp:248`. Adopting the
  // existing correct implementation rather than inventing a third reading.
  //
  // Safe across the corpus: all 1328 files carry the envelope and none has an
  // inner machine with its own object-valued `machine` key, so there is no
  // machine for which the two readings differ.
  const bool enveloped = root.at("machine").is_object();

  // Version belongs to the envelope, not to the machine. It is required and
  // validated there — every corpus file has it, and loosening that would let a
  // file of the wrong major version load silently. The bare Machine schema does
  // not declare `version`, so it is optional for that shape and validated only
  // if a caller supplies one.
  const auto& verField = root.at("version").is_string() ? root.at("version")
                                                        : root.at("machine").at("version");
  if (enveloped && !verField.is_string())
    throw std::runtime_error("Missing required field: version");
  if (verField.is_string()) {
    std::string ver = verField.as_string();
    int major = 0;
    auto dotPos = ver.find('.');
    if (dotPos != std::string::npos) {
      try { major = std::stoi(ver.substr(0, dotPos)); } catch (...) {}
    }
    if (major != 1)
      throw std::runtime_error("Incompatible machine JSON version: " + ver + " (current: 1.0.0)");
  }
  // STA strict-load gate — mirrors the historical MachineLoader.loadFromJSON
  // option of the same name.  Runs before any RealityEvent is constructed so
  // a violating life-safety machine cannot reach the engine.
  if (opts.strictSta) sta::assert_sta_for_life_safety(root);
  const Json& m = enveloped ? root.at("machine") : root;
  if (auto bad = ces_disjoint_violations(m); !bad.empty()) throw NotDisjoint(m.at("name").as_string("unnamed"), bad);
  if (auto bad = dont_care_violations(m); !bad.empty()) throw DontCareMisuse(m.at("name").as_string("unnamed"), bad);
  std::string id = overrideId.value_or(make_id("machine"));
  std::string name = m.at("name").as_string("unnamed");
  std::string desc = m.at("description").as_string();
  ArbiterRule arbiter = ArbiterRule::Passthrough;
  if (!m.at("arbiterRule").is_null()) arbiter = arbiter_from_string(m.at("arbiterRule").as_string("PASSTHROUGH"));
  // Read at intern time so the machine carries it from the moment it is loaded.
  // Absent means "or", which is what every runtime already does, so the whole
  // corpus keeps its present behaviour without declaring the field.
  OutputMergeTransformation outputMerge = OutputMergeTransformation::Or;
  if (!m.at("outputMergeTransformation").is_null())
    outputMerge = output_merge_from_string(m.at("outputMergeTransformation").as_string("or"));
  std::optional<PerceptualMapping> mapping;
  const auto& pm = m.at("perceptualMapping");
  if (pm.is_object()) {
    mapping = PerceptualMapping{parse_region(pm.at("input")), parse_region(pm.at("output")),
                                std::nullopt, std::nullopt};
    if (pm.at("bitsPerElement").is_number()) {
      int bits = static_cast<int>(pm.at("bitsPerElement").as_number());
      if (is_allowed_bits_per_element(bits)) mapping->bitsPerElement = bits;
    }
    // The chain top for the multi-valued fold — machine.schema.json requires it
    // of any machine selecting strong-conjunction or strong-disjunction, and
    // ignores it otherwise. Minimum 1: a chain {0..0} has one rung and folds to
    // nothing useful, and a negative top is not a chain at all.
    if (pm.at("outputAlphabetTop").is_number()) {
      int top = static_cast<int>(pm.at("outputAlphabetTop").as_number());
      if (top >= 1) mapping->outputAlphabetTop = top;
    }
    // A name other than alphabet or binary is a load-time rejection
    // (docs/FOLD_PLACEMENT.md, "How a contribution is read").
    if (pm.is_object() && pm.object().count("outputCellRead")) {
      const Json& read = pm.at("outputCellRead");
      if (!read.is_string() || (read.as_string() != "alphabet" && read.as_string() != "binary"))
        throw std::runtime_error(name + ": outputCellRead " + json::stringify(read) + " is not alphabet or binary");
      mapping->outputCellRead = read.as_string();
    }
  }
  Machine machine(name, desc, arbiter, mapping, id);
  if (m.at("matchAlgorithm").is_string()) machine.matchAlgorithm = comparator_from_declared(m.at("matchAlgorithm").as_string());
  for (const auto& w : comparator_warnings(name, m)) std::cerr << w << "\n";
  machine.outputMergeTransformation = outputMerge;
  if (m.at("latchedOutput").is_bool()) machine.latchedOutput = m.at("latchedOutput").as_bool();
  if (m.at("metadata").is_object()) machine.metadata = m.at("metadata").object();
  // `mutation-bus` interconnections (SURFACE_SPEC "Re-deployment", #972).
  for (const auto& ic : m.at("metadata").at("interconnections").is_array()
                            ? m.at("metadata").at("interconnections").array() : Json::Array{}) {
    if (ic.at("type").as_string() != "mutation-bus") continue;
    const std::string busId = ic.at("id").as_string();
    if (busId.empty() || !ic.at("busInputRegion").is_object() || !ic.at("busOutputRegion").is_object())
      throw std::runtime_error("mutation-bus interconnection needs id, busInputRegion and busOutputRegion");
    machine.buses[busId] = {parse_region(ic.at("busInputRegion")), parse_region(ic.at("busOutputRegion"))};
    if (ic.at("role").as_string() == "notification") machine.notificationBus = busId;
  }
  if (m.at("inputSequences").is_array()) machine.metadata["inputSequences"] = m.at("inputSequences");
  for (const auto& sj : m.at("sequences").is_array() ? m.at("sequences").array() : Json::Array{}) {
    CriticalEventSequence seq(sj.at("name").as_string("unnamed"), sj.at("id").as_string(make_id("sequence")));
    if (sj.at("metadata").is_object()) seq.metadata = sj.at("metadata").object();
    if (sj.at("latchedOutput").is_bool()) seq.latchedOutput = sj.at("latchedOutput").as_bool();
    // Lifecycle fields — same names as the AI runtime; absence is normal.
    if (sj.at("schemaVersion").is_string()) seq.schemaVersion = sj.at("schemaVersion").as_string();
    if (sj.at("deprecatedAt").is_string()) seq.deprecatedAt = sj.at("deprecatedAt").as_string();
    if (sj.at("replacedBy").is_string())   seq.replacedBy   = sj.at("replacedBy").as_string();
    if (sj.at("bus").is_string()) {
      seq.bus = sj.at("bus").as_string();
      if (!machine.buses.count(seq.bus))
        throw std::runtime_error("sequence " + seq.id + " binds unknown bus " + seq.bus);
    }
    for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{}) {
      std::vector<VectorElement> elems;
      for (const auto& ej : vj.at("elements").is_array() ? vj.at("elements").array() : Json::Array{}) {
        VectorElement e;
        e.value = ej.at("value").as_number();
        e.dontCare = e.value == kDontCareSymbol;
        if (ej.at("comparatorType").is_string()) e.comparatorType = comparator_from_declared(ej.at("comparatorType").as_string());
        if (ej.at("threshold").is_number()) e.threshold = ej.at("threshold").as_number();
        elems.push_back(e);
      }
      RealityEvent rv(elems, vj.at("isInitial").as_bool(), vj.at("id").as_string(make_id("vector")));
      rv.matchAlgorithm = machine.matchAlgorithm;
      if (vj.at("metadata").is_object()) rv.metadata = vj.at("metadata").object();
      if (vj.at("latchedOutput").is_bool()) rv.latchedOutput = vj.at("latchedOutput").as_bool();
      for (const auto& nid : vj.at("nextEventIds").is_array() ? vj.at("nextEventIds").array() : Json::Array{}) rv.add_next_vector(nid.as_string());
      for (const auto& oj : vj.at("outputEvents").is_array() ? vj.at("outputEvents").array() : Json::Array{}) {
        std::map<std::string, Json> meta;
        if (oj.at("metadata").is_object()) meta = oj.at("metadata").object();
        rv.add_output_vector({oj.at("id").as_string(make_id("output")), json::to_numbers(oj.at("vector")), meta, now_ms(), {}});
      }
      seq.add_vector(rv);
    }
    machine.add_sequence(seq);
  }
  // The declared form, for the corpus fingerprint (#603): what the file or
  // body declared, minus what ingestion assigns.
  machine.declared = m;
  if (machine.declared.is_object()) machine.declared.object().erase("id");
  {
    std::set<double> alphabet{0.0};
    for (const auto& sj : m.at("sequences").is_array() ? m.at("sequences").array() : Json::Array{})
      for (const auto& vj : sj.at("events").is_array() ? sj.at("events").array() : Json::Array{})
        for (const auto& oj : vj.at("outputEvents").is_array() ? vj.at("outputEvents").array() : Json::Array{})
          for (double v : json::to_numbers(oj.at("vector")))
            if (!std::isnan(v)) alphabet.insert(v);
    machine.outputAlphabet.assign(alphabet.begin(), alphabet.end());
  }
  return machine;
}

std::vector<Machine> load_machines_from_directory(const std::string& directory, const LoadOptions& opts) {
  std::vector<Machine> out;
  namespace fs = std::filesystem;
  if (!fs::exists(directory)) return out;
  std::vector<fs::path> files;
  for (const auto& p : fs::recursive_directory_iterator(directory)) if (p.path().extension() == ".json") files.push_back(p.path());
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    std::ifstream in(file);
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string stem = file.stem().string();
    std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return std::isalnum(c) ? static_cast<char>(std::tolower(c)) : '-'; });
    try {
      out.push_back(load_machine_from_json_string(raw, "machine-" + stem, opts));
      out.back().sourceFile = file.filename().string();
    }
    catch (const NotDisjoint& e) {
      std::string ids;
      for (const auto& x : e.events) ids += (ids.empty() ? "" : ", ") + x;
      std::cerr << "Refused " << file << " (" << e.machine << "): " << e.error << ": " << ids << "\n";
    }
    catch (const std::exception& e) { std::cerr << "Failed to load " << file << ": " << e.what() << "\n"; }
  }
  return out;
}

std::filesystem::path find_machine_file(const std::filesystem::path& directory, const std::string& filename) {
  namespace fs = std::filesystem;
  fs::path flat = directory / filename;
  if (fs::exists(flat) || !fs::exists(directory)) return flat;
  for (const auto& p : fs::recursive_directory_iterator(directory)) {
    if (p.path().filename().string() == filename) return p.path();
  }
  return flat;
}

Json to_json(const RegionMapping& r) { return Json::Object{{"offset", static_cast<double>(r.offset)}, {"length", static_cast<double>(r.length)}}; }
Json to_json(const PerceptualMapping& m) {
  Json::Object out{{"input", to_json(m.input)}, {"output", to_json(m.output)}};
  if (m.bitsPerElement) out["bitsPerElement"] = static_cast<double>(*m.bitsPerElement);
  // Emitted only when declared, exactly as bitsPerElement is: a machine that
  // does not declare a chain top must not grow a field on /api/machines, which
  // is under byte comparison against LSP and Scala.
  if (m.outputAlphabetTop) out["outputAlphabetTop"] = static_cast<double>(*m.outputAlphabetTop);
  if (m.outputCellRead) out["outputCellRead"] = *m.outputCellRead;
  return out;
}

bool is_allowed_bits_per_element(int bits) {
  return bits == 1 || bits == 2 || bits == 4 || bits == 8;
}

void validate_cell_range(const Vector& values, int bitsPerElement) {
  if (!is_allowed_bits_per_element(bitsPerElement)) {
    throw std::range_error("bitsPerElement must be one of 1, 2, 4, 8");
  }
  const int maxValue = (1 << bitsPerElement) - 1;
  for (size_t i = 0; i < values.size(); ++i) {
    double v = values[i];
    if (!std::isfinite(v) || v < 0.0 || v > maxValue || std::floor(v) != v) {
      std::ostringstream ss;
      ss << "cell[" << i << "]=" << v << " does not fit in "
         << bitsPerElement << "-bit cell (range 0.." << maxValue << ")";
      throw std::range_error(ss.str());
    }
  }
}

std::vector<unsigned char> pack_cells(const Vector& values, int bitsPerElement) {
  validate_cell_range(values, bitsPerElement);
  std::vector<unsigned char> bytes((values.size() * static_cast<size_t>(bitsPerElement) + 7) / 8, 0);
  if (bitsPerElement == 8) {
    for (size_t i = 0; i < values.size(); ++i) bytes[i] = static_cast<unsigned char>(values[i]);
    return bytes;
  }
  const unsigned int mask = static_cast<unsigned int>((1 << bitsPerElement) - 1);
  for (size_t i = 0; i < values.size(); ++i) {
    size_t bitIdx = i * static_cast<size_t>(bitsPerElement);
    size_t byteIdx = bitIdx >> 3;
    int shift = 8 - bitsPerElement - static_cast<int>(bitIdx & 7);
    bytes[byteIdx] |= static_cast<unsigned char>((static_cast<unsigned int>(values[i]) & mask) << shift);
  }
  return bytes;
}

Vector unpack_cells(const std::vector<unsigned char>& bytes, size_t length, int bitsPerElement) {
  if (!is_allowed_bits_per_element(bitsPerElement)) {
    throw std::range_error("bitsPerElement must be one of 1, 2, 4, 8");
  }
  size_t required = (length * static_cast<size_t>(bitsPerElement) + 7) / 8;
  if (bytes.size() < required) throw std::range_error("bytes too small for packed cell payload");
  Vector out(length, 0.0);
  if (bitsPerElement == 8) {
    for (size_t i = 0; i < length; ++i) out[i] = bytes[i];
    return out;
  }
  const unsigned int mask = static_cast<unsigned int>((1 << bitsPerElement) - 1);
  for (size_t i = 0; i < length; ++i) {
    size_t bitIdx = i * static_cast<size_t>(bitsPerElement);
    size_t byteIdx = bitIdx >> 3;
    int shift = 8 - bitsPerElement - static_cast<int>(bitIdx & 7);
    out[i] = static_cast<double>((bytes[byteIdx] >> shift) & mask);
  }
  return out;
}

std::string encode_packed_base64(const Vector& values, int bitsPerElement) {
  const auto bytes = pack_cells(values, bitsPerElement);
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    unsigned int b0 = bytes[i];
    unsigned int b1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
    unsigned int b2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
    unsigned int triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kBase64Alphabet[(triple >> 18) & 0x3F]);
    out.push_back(kBase64Alphabet[(triple >> 12) & 0x3F]);
    out.push_back(i + 1 < bytes.size() ? kBase64Alphabet[(triple >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < bytes.size() ? kBase64Alphabet[triple & 0x3F] : '=');
  }
  return out;
}

StorageFootprint storage_footprint(size_t length, int bitsPerElement) {
  if (!is_allowed_bits_per_element(bitsPerElement)) {
    throw std::range_error("bitsPerElement must be one of 1, 2, 4, 8");
  }
  StorageFootprint out;
  out.float64Bytes = length * 8;
  out.packedBytes = (length * static_cast<size_t>(bitsPerElement) + 7) / 8;
  out.shrinkFactor = out.packedBytes == 0 ? 0.0 : static_cast<double>(out.float64Bytes) / static_cast<double>(out.packedBytes);
  return out;
}

Json to_json(const OutputVector& o) {
  Json::Array prov;
  for (const auto& vid : o.provenance) prov.emplace_back(vid);
  Json::Object obj{
    {"id", o.id},
    {"vector", json::numbers(o.vector)},
    {"metadata", o.metadata},
    {"timestamp", static_cast<double>(o.timestamp)},
    {"provenance", prov}
  };
  if (!o.assertedOutputs.empty()) {
    Json::Array members;
    members.reserve(o.assertedOutputs.size());
    for (const auto& m : o.assertedOutputs) {
      Json::Array mprov;
      for (const auto& vid : m.provenance) mprov.emplace_back(vid);
      members.push_back(Json::Object{
        {"outputVectorId", m.outputVectorId},
        {"vector", json::numbers(m.vector)},
        {"provenance", mprov}
      });
    }
    obj["assertedOutputs"] = std::move(members);
  }
  return obj;
}
Json to_json(const SequenceResult& r) {
  Json::Array matched, activated, outputs;
  for (const auto& id : r.matchedVectors) matched.emplace_back(id);
  for (const auto& id : r.activatedVectors) activated.emplace_back(id);
  for (const auto& o : r.assertedOutputs) outputs.push_back(to_json(o));
  return Json::Object{{"matchedEvents", matched}, {"activatedEvents", activated}, {"assertedOutputs", outputs}};
}
Json to_json(const MachineTransitionResult& r) {
  Json::Object seqs;
  for (const auto& [id, sr] : r.sequenceResults) seqs[id] = to_json(sr);
  Json output = r.machineOutput ? to_json(*r.machineOutput) : Json(nullptr);
  // `mergedOutput` is what the machine PRESENTS; `machineOutput` is the
  // arbiter's representative member. The step reports both as
  // `mergedOutputVector` and `outputVector`; this surface reported only the
  // pick, so a caller here could not obtain the presented value at all
  // (RealityEngine_CI#418). Null on a refusing fold, and null is the absence —
  // never an empty array, which would read as a machine that presented zeros.
  Json merged = r.mergedOutput ? Json(json::numbers(*r.mergedOutput)) : Json();
  return Json::Object{{"inputEvent", json::numbers(r.inputVector)}, {"timestamp", static_cast<double>(r.timestamp)}, {"sequenceResults", seqs}, {"machineOutput", output}, {"mergedOutput", merged}, {"arbiterMetadata", Json::Object{{"rule", r.arbiterMetadata.rule}, {"totalInputs", static_cast<double>(r.arbiterMetadata.totalInputs)}, {"sequencesWithOutput", static_cast<double>(r.arbiterMetadata.sequencesWithOutput)}, {"shouldOutput", r.arbiterMetadata.shouldOutput}}}};
}
Json to_json(const TrajectoryEntry& entry) {
  Json::Array cells;
  for (const auto& c : entry.nonZero)
    cells.push_back(Json::Object{{"index", static_cast<double>(c.index)}, {"value", c.value}});
  return Json::Object{
    {"stepNumber", static_cast<double>(entry.stepNumber)},
    {"length", static_cast<double>(entry.length)},
    {"nonZero", cells}
  };
}
Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace,
             bool includeActiveRegions, const StepSelector& selector) {
  // Which machine ids the selector resolves to. Built once from machineResults,
  // which carries the id->name mapping even when the caller asked not to be sent
  // machineResults itself. Needed because mergeBatch, eventBus and activeRegions
  // are keyed by machine *id* while the selector names machines — ids are minted
  // per runtime, so a caller cannot know them (RealityEngine_CI#367).
  std::set<std::string> selectedIds;
  if (selector.active && !selector.machineNames.empty()) {
    for (const auto& [id, mr] : step.machineResults) {
      if (selector.wantsMachineName(mr.machineName)) selectedIds.insert(id);
    }
  }
  const auto keepMachineId = [&](const std::string& id) {
    return selectedIds.count(id) > 0;
  };
  // Every predicate below answers true when no selector was supplied, so the
  // unfiltered wire is unchanged byte-for-byte — several regression stages
  // compare it exactly (SURFACE_SPEC.md).
  const auto keepMerge = [&](const MergeOperation& op) {
    if (!selector.active) return true;
    for (const auto& sid : op.sequenceIds) if (selector.wantsSequence(sid)) return true;
    return keepMachineId(op.machineId);
  };
  const auto keepEvent = [&](const EventBusWrite& w) {
    if (!selector.active) return true;
    if (selector.wantsSequence(w.producerSequenceId)) return true;
    return keepMachineId(w.producerMachineId) || keepMachineId(w.subscriberMachineId);
  };
  const auto keepRegion = [&](const ActiveRegion& r) {
    return !selector.active || keepMachineId(r.machineId);
  };
  const auto keepResult = [&](const std::string& id, const MachineStepResult& mr) {
    if (!selector.active) return true;
    if (selector.wantsMachineName(mr.machineName) || keepMachineId(id)) return true;
    for (const auto& op : step.mergeBatch) {
      if (op.machineId != id) continue;
      for (const auto& sid : op.sequenceIds) if (selector.wantsSequence(sid)) return true;
    }
    return false;
  };

  Json::Object machineResults;
  if (includeMachineResults) {
    for (const auto& [id, mr] : step.machineResults) { if (!keepResult(id, mr)) continue; machineResults[id] = Json::Object{{"machineId", mr.machineId}, {"machineName", mr.machineName}, {"inputEvent", json::numbers(mr.inputVector)}, {"outputVector", mr.outputVector ? Json(json::numbers(*mr.outputVector)) : Json(nullptr)}, {"mergedOutputVector", mr.mergedOutputVector ? Json(json::numbers(*mr.mergedOutputVector)) : Json(nullptr)}, {"outputMergeTransformation", mr.outputMergeTransformation}, {"inputRegion", to_json(mr.inputRegion)}, {"outputRegion", mr.outputRegion ? to_json(*mr.outputRegion) : Json(nullptr)}, {"transitionResult", to_json(mr.transitionResult)}}; }
  }
  Json::Array regions;
  if (includeActiveRegions) {
    for (const auto& r : step.activeRegions) { if (!keepRegion(r)) continue; regions.push_back(Json::Object{{"offset", static_cast<double>(r.offset)}, {"length", static_cast<double>(r.length)}, {"machineId", r.machineId}, {"type", r.type}}); }
  }
  Json::Array mergeBatch;
  for (const auto& op : step.mergeBatch) {
    // Skipped before the entry is built, not filtered afterwards. Constructing
    // the whole batch and then dropping entries would leave the allocation cost
    // — which is the defect — exactly where it was.
    if (!keepMerge(op)) continue;
    Json::Array provArr;
    for (const auto& vid : op.provenance) provArr.emplace_back(vid);
    // `sequenceIds` (array) replaces `sequenceId` (string), and `outputIndex`
    // is gone with the per-firing entry it indexed (FOLD_PLACEMENT.md 7). RE and
    // PE move together: a PE reading `sequenceId` off a new RE gets nothing, and
    // the reverse — a new PE reading an old RE — is worse, because a missing
    // array reads as "no contributors" rather than as an error.
    Json::Object obj{
      {"region", to_json(op.region)},
      {"machineId", op.machineId},
      // The key the batch is ordered by, on the wire so a consumer can verify
      // the order it is told to rely on (SURFACE_SPEC.md, "Merge batch").
      {"machineName", op.machineName},
      {"outputMergeTransformation", to_string(op.outputMergeTransformation)},
      {"sequenceIds", json::strings(op.sequenceIds)},
      {"values", json::numbers(op.values)},
      {"provenance", provArr},
      // Filled by the server from the K-line tracker; [] with capture off.
      {"klines", Json::Array{}}
    };
    if (op.hold) obj["hold"] = true;
    if (op.governance) obj["governance"] = to_json(*op.governance);
    if (op.deprecation) {
      Json::Object d{
        {"since",   op.deprecation->since},
        {"ageDays", static_cast<double>(op.deprecation->ageDays)},
      };
      if (!op.deprecation->replacedBy.empty()) d["replacedBy"] = op.deprecation->replacedBy;
      obj["deprecation"] = std::move(d);
    }
    mergeBatch.push_back(std::move(obj));
  }
  // Event bus writes — emitted whenever a producer's fired sequence
  // matches a meta-machine's compose subscription.  Empty for runtimes
  // without meta-CES wiring.
  Json::Array eventBus;
  for (const auto& w : step.eventBus) {
    if (!keepEvent(w)) continue;
    Json::Array prov;
    for (const auto& vid : w.provenance) prov.emplace_back(vid);
    eventBus.push_back(Json::Object{
      {"producerMachineId", w.producerMachineId},
      {"producerSequenceId", w.producerSequenceId},
      {"subscriberMachineId", w.subscriberMachineId},
      {"bitOffset", static_cast<double>(w.bitOffset)},
      {"value", w.value},
      {"provenance", prov}
    });
  }
  Json::Object out{{"stepNumber", static_cast<double>(step.stepNumber)}, {"timestamp", static_cast<double>(step.timestamp)}};
  // Omitted, not emptied, when not requested (SURFACE_SPEC.md, "Requesting less
  // than the full step"). An empty array is the claim that no regions were
  // active, which is a different statement from "not asked for" — and the parity
  // stage compares key sets, so emptying it would read as agreement between a
  // runtime that had nothing to report and one that was never asked.
  if (includeActiveRegions) out["activeRegions"] = regions;
  // mergeBatch is the authoritative synchronization result — clients should
  // apply these region writes to stay in sync. The dense perceptualSpace
  // payload is a debug projection of the post-merge state and may be omitted
  // via includePerceptualSpace=false.
  out["mergeBatch"] = mergeBatch;
  out["eventBus"] = eventBus;
  if (includePerceptualSpace) {
    out["perceptualSpace"] = json::numbers(step.perceptualSpace);
    out["perceptualSpaceIsDebugProjection"] = true;
  }
  if (includeMachineResults) out["machineResults"] = machineResults;
  return out;
}
Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace,
             bool includeActiveRegions) {
  return to_json(step, includeMachineResults, includePerceptualSpace, includeActiveRegions,
                 StepSelector{});
}
Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace) {
  return to_json(step, includeMachineResults, includePerceptualSpace, true);
}
Json to_json(const SimulationStep& step, bool includeMachineResults) {
  return to_json(step, includeMachineResults, true, true);
}
Json to_json(const SimulationStep& step) {
  return to_json(step, true);
}
// Serialization is a read: it reports the validated flag and never writes it
// back. A source whose TTL lapsed reads inactive here while `s.active` stays
// as stored, so asking what the sources are cannot change what they are — and
// a later reading through update_sensor_value() brings the source straight
// back without needing a reset to undo a serialization side effect.
Json to_json(const SourceConfig& s, long long now) {
  Json::Object o{{"id", s.id}, {"name", s.name}, {"region", to_json(s.region)}, {"active", source_reported_active(s, now)}, {"type", s.kind}};
  if (s.kind == "test") {
    Json::Array inputs;
    for (const auto& v : s.inputs) inputs.push_back(json::numbers(v));
    o["machineId"] = s.machineId; o["machineName"] = s.machineName; o["sequenceName"] = s.sequenceName; o["inputs"] = inputs; o["loop"] = s.loop; o["metadata"] = s.sequenceMetadata; o["sequence"] = s.testSequence;
  } else if (s.kind == "sensor") {
    o["sensorId"] = s.sensorId; o["lastValue"] = json::numbers(s.lastValue); o["lastUpdated"] = s.lastUpdated ? Json(static_cast<double>(*s.lastUpdated)) : Json(nullptr); o["ttlMs"] = static_cast<double>(s.ttlMs);
    if (!s.origin.empty()) o["origin"] = s.origin;
    if (!s.originInstance.empty()) o["originInstance"] = s.originInstance;
    if (s.foreignOrigin) o["foreignOrigin"] = true;
  } else {
    o["pattern"] = to_string(s.pattern); o["frequency"] = s.frequency; o["amplitude"] = s.amplitude; o["dcOffset"] = s.dcOffset;
  }
  return o;
}
// Single-source convenience. A pass over more than one source must take its own
// clock reading and hand it in, so the whole payload is validated against one
// instant.
Json to_json(const SourceConfig& s) { return to_json(s, now_ms()); }

namespace {
std::string prom_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"':  out += "\\\""; break;
      case '\n': out += "\\n";  break;
      default:   out.push_back(c);
    }
  }
  return out;
}

// Variant that accepts an arbitrary number of label pairs.  Used by the
// /api/metrics emitter to prepend baseLabels (e.g. runtime="cpp") onto
// every metric line without duplicating the call sites for the base case.
std::string prom_labels_v(const std::vector<std::pair<std::string, std::string>>& base,
                          std::initializer_list<std::pair<const char*, std::string>> extras) {
  std::string out;
  if (base.empty() && extras.size() == 0) return out;
  out += "{";
  bool first = true;
  for (const auto& [k, v] : base) {
    if (!first) out += ",";
    first = false;
    out += k;
    out += "=\"";
    out += prom_escape(v);
    out += "\"";
  }
  for (const auto& [k, v] : extras) {
    if (!first) out += ",";
    first = false;
    out += k;
    out += "=\"";
    out += prom_escape(v);
    out += "\"";
  }
  out += "}";
  return out;
}

// Split a tab-joined coverage map key back into its labels.
std::vector<std::string> split_key(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == '\t') { out.push_back(cur); cur.clear(); } else cur.push_back(c);
  }
  out.push_back(cur);
  return out;
}
} // anonymous namespace

void SemanticAuditLog::record(const Machine& machine, const MachineTransitionResult& result) {
  std::lock_guard<std::mutex> lock(mutex);
  for (const auto& [sequenceId, sr] : result.sequenceResults) {
    if (sr.matchedVectors.empty()) continue;
    const bool completed = !sr.assertedOutputs.empty();
    std::string determinationId, actionCode, ragStatus;
    if (completed) {
      const auto& output = sr.assertedOutputs.front();
      determinationId = output.id;
      auto action = output.metadata.find("action");
      if (action != output.metadata.end() && action->second.is_string()) actionCode = action->second.as_string();
      auto rag = output.metadata.find("ragStatusCode");
      if (rag != output.metadata.end() && rag->second.is_string()) ragStatus = rag->second.as_string();
    }
    for (const auto& stepId : sr.matchedVectors) {
      records.push_back(SequenceObservation{now_ms(), machine.id, machine.name, sequenceId, stepId,
                                            completed, determinationId, actionCode, ragStatus});
      while (records.size() > Capacity) records.pop_front();
    }
  }
}

std::vector<SequenceObservation> SemanticAuditLog::recent(size_t limit) const {
  std::lock_guard<std::mutex> lock(mutex);
  const size_t bounded = std::min(limit, records.size());
  return std::vector<SequenceObservation>(records.end() - static_cast<long>(bounded), records.end());
}

size_t SemanticAuditLog::size() const {
  std::lock_guard<std::mutex> lock(mutex);
  return records.size();
}

void SemanticAuditLog::clear() {
  std::lock_guard<std::mutex> lock(mutex);
  records.clear();
}

void CesCoverageRegistry::record(const Machine& machine, const MachineTransitionResult& result) {
  std::string base = machine.id + "\t" + machine.name;
  steps[base] += 1;
  for (const auto& [sequenceId, sr] : result.sequenceResults) {
    for (const auto& vectorId : sr.matchedVectors) {
      matched[base + "\t" + sequenceId + "\t" + vectorId] += 1;
    }
    for (const auto& vectorId : sr.activatedVectors) {
      activated[base + "\t" + sequenceId + "\t" + vectorId] += 1;
    }
    if (result.arbiterMetadata.shouldOutput && !sr.assertedOutputs.empty()) {
      outputs[base + "\t" + sequenceId] += static_cast<long long>(sr.assertedOutputs.size());
    }
  }
}

void CesCoverageRegistry::record_paging_decision(const std::string& ownerTeam,
                                                  const std::string& processStatus,
                                                  const std::string& ragStatusCode,
                                                  const std::string& machineId) {
  pagingDecisions[ownerTeam + "\t" + processStatus + "\t" + ragStatusCode + "\t" + machineId] += 1;
}

void CesCoverageRegistry::record_deprecated_fire(const std::string& machineId,
                                                  const std::string& machineName,
                                                  const std::string& sequenceId,
                                                  const std::string& replacedBy) {
  deprecatedFires[machineId + "\t" + machineName + "\t" + sequenceId + "\t" + replacedBy] += 1;
}

void CesCoverageRegistry::reset() {
  matched.clear();
  activated.clear();
  outputs.clear();
  steps.clear();
  pagingDecisions.clear();
  deprecatedFires.clear();
  startedAtMs = now_ms();
}

std::string CesCoverageRegistry::to_prometheus_text(
    const std::map<std::string, Machine>& machines,
    const std::vector<std::pair<std::string, std::string>>& baseLabels) const {
  std::ostringstream out;
  size_t totalSequences = 0, totalVectors = 0;
  for (const auto& [_, m] : machines) {
    for (const auto& seq : m.all_sequences()) {
      ++totalSequences;
      totalVectors += seq.all_vectors().size();
    }
  }

  // bl() renders only the base labels (used for the unlabelled gauges so
  // they still carry the runtime tag).  An empty baseLabels produces an
  // empty string, preserving the historical `ces_machines_total N` form.
  auto bl = [&]() -> std::string { return prom_labels_v(baseLabels, {}); };

  out << "# HELP ces_machines_total Number of machines loaded into the reality engine.\n";
  out << "# TYPE ces_machines_total gauge\n";
  out << "ces_machines_total" << bl() << " " << machines.size() << "\n";

  out << "# HELP ces_sequences_total Number of sequences across all registered machines.\n";
  out << "# TYPE ces_sequences_total gauge\n";
  out << "ces_sequences_total" << bl() << " " << totalSequences << "\n";

  out << "# HELP ces_vectors_total Number of event vectors across all registered machines.\n";
  out << "# TYPE ces_vectors_total gauge\n";
  out << "ces_vectors_total" << bl() << " " << totalVectors << "\n";

  out << "# HELP ces_vector_matched_total Number of times a vector matched its input during a transition phase.\n";
  out << "# TYPE ces_vector_matched_total counter\n";
  for (const auto& [k, count] : matched) {
    auto parts = split_key(k);
    if (parts.size() == 4) {
      out << "ces_vector_matched_total"
          << prom_labels_v(baseLabels, {{"machine", parts[1]}, {"machine_id", parts[0]}, {"sequence", parts[2]}, {"vector", parts[3]}})
          << " " << count << "\n";
    }
  }

  out << "# HELP ces_vector_activated_total Number of times a vector was activated as a successor in a transition.\n";
  out << "# TYPE ces_vector_activated_total counter\n";
  for (const auto& [k, count] : activated) {
    auto parts = split_key(k);
    if (parts.size() == 4) {
      out << "ces_vector_activated_total"
          << prom_labels_v(baseLabels, {{"machine", parts[1]}, {"machine_id", parts[0]}, {"sequence", parts[2]}, {"vector", parts[3]}})
          << " " << count << "\n";
    }
  }

  out << "# HELP ces_sequence_outputs_total Number of asserted outputs emitted by a sequence.\n";
  out << "# TYPE ces_sequence_outputs_total counter\n";
  for (const auto& [k, count] : outputs) {
    auto parts = split_key(k);
    if (parts.size() == 3) {
      out << "ces_sequence_outputs_total"
          << prom_labels_v(baseLabels, {{"machine", parts[1]}, {"machine_id", parts[0]}, {"sequence", parts[2]}})
          << " " << count << "\n";
    }
  }

  out << "# HELP ces_machine_steps_total Number of process_input calls observed for this machine.\n";
  out << "# TYPE ces_machine_steps_total counter\n";
  for (const auto& [k, count] : steps) {
    auto parts = split_key(k);
    if (parts.size() == 2) {
      out << "ces_machine_steps_total"
          << prom_labels_v(baseLabels, {{"machine", parts[1]}, {"machine_id", parts[0]}})
          << " " << count << "\n";
    }
  }

  // Paging decisions resolved by the governance contract — same label
  // shape as the AI runtime so a single Prom scrape config covers both.
  // The `machine` (name) label is derived from machine_id so the dashboard
  // `machine=~"$machine"` filter resolves; the event hash key carries id
  // only because owner_team/process_status are the partitioning axes.
  out << "# HELP ces_paging_decisions_total Number of governance-resolved paging decisions issued by the engine.\n";
  out << "# TYPE ces_paging_decisions_total counter\n";
  for (const auto& [k, count] : pagingDecisions) {
    auto parts = split_key(k);
    if (parts.size() == 4) {
      auto mit = machines.find(parts[3]);
      std::string mname = (mit != machines.end()) ? mit->second.name : "";
      out << "ces_paging_decisions_total"
          << prom_labels_v(baseLabels, {
            {"owner_team",      parts[0]},
            {"process_status",  parts[1]},
            {"rag_status_code", parts[2]},
            {"machine_id",      parts[3]},
            {"machine",         mname},
          })
          << " " << count << "\n";
    }
  }

  // Deprecated-sequence fires — non-zero means a sequence past its
  // deprecation date is still emitting outputs in production.
  out << "# HELP ces_deprecated_fires_total Number of times a deprecated sequence emitted output.\n";
  out << "# TYPE ces_deprecated_fires_total counter\n";
  for (const auto& [k, count] : deprecatedFires) {
    auto parts = split_key(k);
    if (parts.size() == 4) {
      out << "ces_deprecated_fires_total"
          << prom_labels_v(baseLabels, {
            {"machine",     parts[1]},
            {"machine_id",  parts[0]},
            {"sequence",    parts[2]},
            {"replaced_by", parts[3]},
          })
          << " " << count << "\n";
    }
  }

  // Zero-baseline counter series — dashboards plot rate() / by(machine)
  // against these before any events fire.  Event-keyed series above carry
  // sequence/vector sub-labels so they live in a distinct Prom label set
  // and coexist without duplication; ces_machine_steps_total has the same
  // label shape as its baseline so we skip machines already seen in the
  // events hash.
  std::set<std::string> seenSteps;
  for (const auto& [k, _v] : steps) {
    auto parts = split_key(k);
    if (parts.size() == 2) seenSteps.insert(parts[0]);
  }
  for (const auto& [_id, m] : machines) {
    out << "ces_vector_matched_total"   << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}}) << " 0\n";
    out << "ces_vector_activated_total" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}}) << " 0\n";
    out << "ces_sequence_outputs_total" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}}) << " 0\n";
    out << "ces_deprecated_fires_total" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}}) << " 0\n";
    if (!seenSteps.count(m.id)) {
      out << "ces_machine_steps_total"  << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}}) << " 0\n";
    }
  }

  // Per-machine "code-coverage at the operational-state level" gauges.
  out << "# HELP ces_unfired_sequences Number of sequences in this machine that have never emitted output.\n";
  out << "# TYPE ces_unfired_sequences gauge\n";
  for (const auto& [_, m] : machines) {
    int total = 0, fired = 0;
    for (const auto& seq : m.all_sequences()) {
      ++total;
      if (outputs.count(m.id + "\t" + m.name + "\t" + seq.id) > 0) ++fired;
    }
    out << "ces_unfired_sequences" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}})
        << " " << (total - fired) << "\n";
  }

  out << "# HELP ces_unfired_vectors Number of vectors in this machine that have never matched or activated.\n";
  out << "# TYPE ces_unfired_vectors gauge\n";
  for (const auto& [_, m] : machines) {
    int total = 0, fired = 0;
    for (const auto& seq : m.all_sequences()) {
      for (const auto& v : seq.all_vectors()) {
        ++total;
        std::string key = m.id + "\t" + m.name + "\t" + seq.id + "\t" + v.id;
        if (matched.count(key) > 0 || activated.count(key) > 0) ++fired;
      }
    }
    out << "ces_unfired_vectors" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}})
        << " " << (total - fired) << "\n";
  }

  out << "# HELP ces_machine_sequence_count Total sequences declared by this machine.\n";
  out << "# TYPE ces_machine_sequence_count gauge\n";
  for (const auto& [_, m] : machines) {
    out << "ces_machine_sequence_count" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}})
        << " " << m.sequence_count() << "\n";
  }

  out << "# HELP ces_machine_vector_count Total vectors declared by this machine.\n";
  out << "# TYPE ces_machine_vector_count gauge\n";
  for (const auto& [_, m] : machines) {
    out << "ces_machine_vector_count" << prom_labels_v(baseLabels, {{"machine", m.name}, {"machine_id", m.id}})
        << " " << m.total_vector_count() << "\n";
  }

  long long uptimeMs = now_ms() - startedAtMs;
  out << "# HELP ces_registry_uptime_seconds Seconds since the coverage registry was instantiated.\n";
  out << "# TYPE ces_registry_uptime_seconds gauge\n";
  out << "ces_registry_uptime_seconds" << bl() << " " << (uptimeMs / 1000.0) << "\n";

  return out.str();
}

// ── Governance resolver ─────────────────────────────────────────────────────

namespace {
bool values_match(const std::vector<double>& a, const Json& b) {
  if (!b.is_array()) return false;
  const auto& arr = b.array();
  if (arr.size() != a.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (!arr[i].is_number()) return false;
    if (arr[i].as_number() != a[i]) return false;
  }
  return true;
}

std::string js(const Json& v, const std::string& fallback = "") {
  return v.is_string() ? v.as_string() : fallback;
}
} // namespace

std::optional<PagingDecision> resolve_governance(
    const Machine& machine, const std::string& sequenceId, const std::vector<double>& values) {
  auto tcIt = machine.metadata.find("triggerConfig");
  if (tcIt == machine.metadata.end() || !tcIt->second.is_object()) return std::nullopt;
  auto rulesField = tcIt->second.at("rules");
  if (!rulesField.is_array()) return std::nullopt;

  const Json* match = nullptr;
  for (const auto& rule : rulesField.array()) {
    if (!rule.is_object()) continue;
    if (js(rule.at("sequenceId")) != sequenceId) continue;
    if (!values_match(values, rule.at("outputMatches"))) continue;
    match = &rule;
    break;
  }
  if (!match) return std::nullopt;

  // Machine-level governance defaults.
  auto govIt = machine.metadata.find("governance");
  bool hasMachineGov = govIt != machine.metadata.end() && govIt->second.is_object();
  const Json& mGov = hasMachineGov ? govIt->second : Json(nullptr);

  // Rule-level overrides.
  Json ruleGov = match->at("governance");

  PagingDecision d;
  d.machineId      = machine.id;
  d.machineName    = machine.name;
  d.sequenceId     = sequenceId;
  d.ragStatusCode  = js(match->at("ragStatusCode"));
  d.processStatus  = js(match->at("processStatus"));
  d.description    = js(match->at("description"));

  // Precedence: rule override → machine defaults → empty.
  d.ownerTeam = js(ruleGov.at("ownerTeam"),
                   hasMachineGov ? js(mGov.at("ownerTeam"), "unrouted") : "unrouted");
  d.runbook = js(ruleGov.at("runbook"),
                 hasMachineGov ? js(mGov.at("runbook")) : "");
  d.escalationPolicy = js(ruleGov.at("escalationPolicy"),
                          hasMachineGov ? js(mGov.at("escalationPolicy")) : "");

  // SLA: rule.slaSeconds wins; else machine.sla[processStatus]; else nullopt.
  if (ruleGov.is_object() && ruleGov.at("slaSeconds").is_number()) {
    d.slaSeconds = static_cast<int>(ruleGov.at("slaSeconds").as_number());
  } else if (hasMachineGov && mGov.at("sla").is_object() && !d.processStatus.empty()) {
    const auto& slaObj = mGov.at("sla").object();
    auto it = slaObj.find(d.processStatus);
    if (it != slaObj.end() && it->second.is_number()) {
      d.slaSeconds = static_cast<int>(it->second.as_number());
    }
  }

  // Contact: rule.contact > machine.contact > empty.
  auto pickContact = [&](const std::string& field) -> std::string {
    if (ruleGov.is_object() && ruleGov.at("contact").is_object()) {
      auto v = ruleGov.at("contact").at(field);
      if (v.is_string()) return v.as_string();
    }
    if (hasMachineGov && mGov.at("contact").is_object()) {
      auto v = mGov.at("contact").at(field);
      if (v.is_string()) return v.as_string();
    }
    return "";
  };
  d.contactPrimary   = pickContact("primary");
  d.contactSecondary = pickContact("secondary");

  d.hasMachineGovernance = hasMachineGov;
  if (ruleGov.is_object())      d.source = "rule-with-override";
  else if (hasMachineGov)       d.source = "rule-only";
  else                          d.source = "machine-fallback";
  return d;
}

Json to_json(const PagingDecision& d) {
  Json::Object o;
  o["machineId"]            = d.machineId;
  o["machineName"]          = d.machineName;
  o["sequenceId"]           = d.sequenceId;
  o["ragStatusCode"]        = d.ragStatusCode.empty() ? Json(nullptr) : Json(d.ragStatusCode);
  o["actionCode"]           = d.actionCode.empty() ? Json(nullptr) : Json(d.actionCode);
  o["processStatus"]        = d.processStatus.empty() ? Json(nullptr) : Json(d.processStatus);
  o["ownerTeam"]            = d.ownerTeam;
  o["slaSeconds"]           = d.slaSeconds ? Json(static_cast<double>(*d.slaSeconds)) : Json(nullptr);
  o["runbook"]              = d.runbook.empty() ? Json(nullptr) : Json(d.runbook);
  o["escalationPolicy"]     = d.escalationPolicy.empty() ? Json(nullptr) : Json(d.escalationPolicy);
  Json::Object contact;
  if (!d.contactPrimary.empty())   contact["primary"]   = d.contactPrimary;
  if (!d.contactSecondary.empty()) contact["secondary"] = d.contactSecondary;
  o["contact"]              = contact;
  if (!d.description.empty()) o["description"] = d.description;
  o["source"]               = d.source;
  o["hasMachineGovernance"] = d.hasMachineGovernance;
  return o;
}

Json worker_pool_metrics_json() {
  auto m = domain_workers().metrics();
  return Json::Object{
    {"workers", static_cast<double>(m.workers)},
    {"queued", static_cast<double>(m.queued)},
    {"active", static_cast<double>(m.active)},
    {"completed", static_cast<double>(m.completed)},
    {"rejected", static_cast<double>(m.rejected)},
    {"capacity", static_cast<double>(m.capacity)}
  };
}

} // namespace reality
