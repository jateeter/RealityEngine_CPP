#pragma once
// K-lines: episodes captured at their corpus boundaries while the engine steps,
// kept in a persistent store per engine instance (RealityEngine_CI#603,
// RealityEngine_CPP#178).
//
// The specification is RealityEngine_CI SURFACE_SPEC.md: "Boundaries: where a
// K-line starts and ends", "Paths that dwell, fork or merge", "Scope",
// "Identity, clock and parity", "Managing K-lines during operation", "The
// K-line store" and "Record". This is the RE half: the episode, its active
// lists, OSRE, OSRE(m) and scope. The PE records the ISRE composition.
//
// The tracker observes committed steps; it never re-derives the transition
// rule. Each step it reads, per sequence, which events matched and which were
// activated (SequenceResult) and which are active afterwards (the running
// machine), and combines that with its own record of which K-line holds which
// event.

#include "reality/json.hpp"
#include "reality/reality.hpp"

#include <filesystem>
#include <mutex>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace reality::kline {

// RFC 8785 (JCS) serialization of a JSON value: keys in code-point order,
// numbers in ECMAScript form, the minimal escapes.
std::string jcs(const Json& value);
// Lower-case hex SHA-256.
std::string sha256_hex(const std::string& bytes);
// The corpus fingerprint `sha256/resident-declared-v1` over (name, declared
// machine object) pairs, SURFACE_SPEC "Corpus fingerprint".
std::string corpus_fingerprint(const std::vector<std::pair<std::string, Json>>& declared);

struct Stamp {
  std::string instance;
  long long lamport = 0;
  long long commit = 0;
  long step = 0;
  Json json() const;
  static Stamp from(const Json& j);
};

struct Controls {
  bool capture = false;
  int feedbackHops = 3;
  long long storeMaxBytes = 2LL * 1024 * 1024 * 1024;
  // The control that names storeMaxBytes, for the budget warning: the PE's
  // composition store shares this store with its own (isreStoreMaxBytes).
  std::string budgetName = "klineStoreMaxBytes";
  // The longest window, in steps (SURFACE_SPEC "Windows", the span limit):
  // applied to K-lines that open after it changes.
  int maxSpan = 256;
  // Phase 2, flow windows: whether new flow K-lines open, and the quiet steps
  // that close one (SURFACE_SPEC "Flow windows", readings 14-21).
  bool flowCapture = false;
  int quietSteps = 3;
};

// GET /api/klines filters (re-kline/2 added kind and openReason; re-kline/3
// retired chain, RealityEngine_CI#1103).
struct ListFilter {
  std::optional<std::string> outcome, machine, sequence, kind, openReason;
};

// One machine's operation in a step's mergeBatch, by corpus name.
struct Op {
  std::string machine;
  RegionMapping region;
  Vector values;
  std::vector<std::string> sequenceIds;
};

struct ActiveEntry {
  std::string machine;
  std::string sequence;
  std::string event;
  bool justMatched = false;
  bool operator==(const ActiveEntry& o) const {
    return machine == o.machine && sequence == o.sequence && event == o.event && justMatched == o.justMatched;
  }
};

// What the tracker reads at a step's completion point.
struct StepView {
  long step = 0;
  long long commit = 0;
  const SimulationStep* simulation = nullptr;
  const std::map<std::string, Machine>* running = nullptr;
  const TrajectoryEntry* isre = nullptr;
  const TrajectoryEntry* osre = nullptr;
  // The held output regions after this step (SURFACE_SPEC 1.6.3), for a
  // K-line's heldBefore (re-kline/4, RealityEngine_CI#1134).
  const std::vector<PerceptualSpaceRuntime::HeldSnapshot>* held = nullptr;
  std::string fingerprint;
};

// The append-only store under <INSTANCE_KLINE_DIR>/<uuid>/.
class Store {
public:
  Store() = default;
  // `dir` empty: an in-memory store (an instance whose UUID was minted, or a
  // test). Throws when an on-disk store cannot be opened.
  //
  // Constructing one reads nothing: the segments are read the first time
  // anything needs them (owner ruling 2026-12-02, SURFACE_SPEC "The K-line
  // store", loading on demand). A store of ~900 MB read at boot held the
  // engine off its port past every health wait.
  explicit Store(std::filesystem::path dir);
  bool loaded() const { return loaded_; }

  bool persistent() const { return !dir_.empty(); }
  const std::filesystem::path& dir() const { return dir_; }

  // Appends the step's lines (records and events, in order) and makes them
  // durable before returning. `fingerprint` seals the segment when it changes.
  void append(const std::vector<Json>& lines, const std::string& fingerprint, long long commit);
  void checkpoint(const Json& open);
  std::optional<Json> read_checkpoint() const;

  struct Meta {
    std::string id;
    std::string machine;
    std::string sequence;
    std::string outcome;
    std::string format;      // re-kline/1, /2 or /3
    std::string kind = "episode";  // episode | flow | splice
    std::string openReason = "departure";
    long long closeCommit = 0;
    long closeStep = 0;
    long openStep = 0;
    size_t line = 0;  // index into lines_ (in-memory) or the line offset on disk
    std::string segment;
    std::uint64_t offset = 0;
  };
  const std::vector<Meta>& records() const { ensure_loaded(); return metas_; }
  std::optional<Json> record(const std::string& id) const;
  Json record_at(const Meta& m) const;
  // The stored line of a record or event, byte for byte (bundles carry it).
  std::string raw_at(const Meta& m) const;
  std::vector<std::string> raw_events(const std::string& id) const;

  Json stats(const Controls& controls) const;
  std::vector<std::string> warnings(const Controls& controls) const;
  void mark_exported(const std::set<std::string>& segments);
  void enforce_budget(const Controls& controls);
  // The budget warnings as of the last budget check, export or control change,
  // readable from any thread without the engine's lock: /api/health carries
  // them (SURFACE_SPEC "The K-line store", budget), and health never waits on
  // a step.
  void refresh_warnings(const Controls& controls);
  std::vector<std::string> cached_warnings() const;

private:
  struct WarnCache { mutable std::mutex m; std::vector<std::string> warnings; };
  std::shared_ptr<WarnCache> warnCache_ = std::make_shared<WarnCache>();
  Controls lastControls_;
  void enforce_budget_now(const Controls& controls);
  struct Segment {
    std::string name;
    std::uint64_t bytes = 0;
    bool sealed = false;
    bool exported = false;
    std::string sha256;
    std::string fingerprint;
    long long firstCommit = 0;
    long long lastCommit = 0;
    bool archived = false;
    std::string format;  // the K-line record format it holds, once it holds one
  };
  std::filesystem::path dir_;
  // Filled by load(), which the first use runs; mutable so a const reader can.
  mutable bool loaded_ = false;
  mutable std::vector<Segment> segments_;
  mutable std::vector<Meta> metas_;
  mutable std::map<std::string, size_t> byId_;
  // sustain-end events per K-line: (through, raw line, at-commit)
  mutable std::map<std::string, std::vector<std::pair<long, std::string>>> events_;
  std::vector<std::string> lines_;  // in-memory store only
  static constexpr std::uint64_t kSealBytes = 64ULL * 1024 * 1024;

  void load();
  void ensure_loaded() const;
  void write_manifest() const;
  void write_index() const;
  Segment& active_segment(const std::string& fingerprint, long long commit, const std::string& format);
  void seal(Segment& s);
  void index_line(const std::string& raw, const std::string& segment, std::uint64_t offset, size_t line);
};

// "Readings that pin the rules" 7: a record's path and pairs with each run
// folded into its first step, `repeat` counting the further identical steps.
// A re-kline/1 record is folded by the same rule before it is compared.
void fold_runs(Json& record);

class Tracker {
public:
  using Tick = std::function<long long()>;

  Tracker(std::string instance, Store store, Tick tick);

  Controls& controls() { return controls_; }
  const Controls& controls() const { return controls_; }
  Store& store() { return store_; }
  const Store& store() const { return store_; }
  // The store's budget warnings for /api/health, without the engine's lock.
  std::vector<std::string> health_warnings() const { return store_.cached_warnings(); }
  void refresh_budget() { store_.refresh_warnings(controls_); }

  // At boot: closes every K-line in the checkpoint `interrupted` ("shutdown")
  // at the step it was checkpointed, and ends every sustain there.
  void recover();
  // klineCapture turned on (at boot or at runtime): capture starts afresh,
  // first closing what the checkpoint holds, as at boot (SURFACE_SPEC
  // "Controls"). Turning it off is `controls().capture = false`, which leaves
  // the store and its checkpoint untouched.
  void start_capture();
  // klineCapture on at boot (RE_KLINE_CAPTURE): capture is on, and starts, as
  // start_capture does, at the first step, reset or removal that needs it, so
  // boot reads no part of the store.
  void start_capture_on_demand() { controls_.capture = true; pendingStart_ = true; }
  // Starts a pending capture now. Every K-line read route calls it first, so
  // the checkpoint's open K-lines are closed before the store answers anyone:
  // the store's first reader, not only its first step, is the demand.
  void begin_if_pending() { if (pendingStart_) start_capture(); }
  // A committed step (its commit tick already taken).
  void on_step(const StepView& view);
  // A reset: every open K-line closes `interrupted` ("reset") at `last`, the
  // last committed step, and every sustain ends there.
  void on_reset();
  // A machine removed at runtime: its open K-lines close `interrupted`
  // ("machine-removed") and its sustains end.
  void on_machine_removed(const std::string& machineName);
  // A re-deployment swapped in at the boundary after the last committed step
  // (SURFACE_SPEC "Re-deployment", #972): the open K-lines of the CHANGED
  // sequences (changed or removed) close `interrupted` ("machine-redeployed")
  // at that step and their sustains end. A REMOVED sequence's active events
  // leave the active list; a changed one's stay, so an `entry` opens on them at
  // the next step. Unchanged sequences' K-lines continue.
  void on_machine_redeployed(const std::string& machineName, const std::set<std::string>& changed,
                             const std::set<std::string>& removed);

  Json open_json() const;
  Json list(const std::optional<std::string>& outcome, const std::optional<std::string>& machine,
            const std::optional<std::string>& sequence, long long since, int limit) const;
  Json list(const ListFilter& filter, long long since, int limit) const;
  // The active lists capture starts from, read from the running machines when
  // capture starts mid-drive and after a restore, so a path already in flight
  // opens an `entry` K-line (SURFACE_SPEC "Windows", openings).
  void set_baseline(const std::map<std::string, Machine>& running,
                    const std::vector<PerceptualSpaceRuntime::HeldSnapshot>& held = {});
  std::optional<Json> get(const std::string& id) const;
  Json stats() const;
  // A re-kline-bundle/1: JSON Lines, header first. Marks the segments it
  // covered as exported.
  std::string export_bundle(const std::set<std::string>& outcomes, long long since,
                            const std::set<std::string>& machines);

  // Kept for the server's corpus facts; the ring no longer depends on it.
  void set_longest_path(int l) { longestPath_ = l; }
  // W = klineMaxSpan x (hops + 1), the start-state ring's depth (SURFACE_SPEC
  // "Windows", the span limit).
  int ring_depth() const { return controls_.maxSpan * (controls_.feedbackHops + 1); }

  // Exposed for tests: the K-line ids open and sustaining now.
  std::vector<std::string> open_ids() const;

  // The last captured step's K-line delta and what asserted at it, for the
  // step response (SURFACE_SPEC "The step's K-line delta", "What each entry
  // reports about its fold"; RealityEngine_CI#972). `step` is -1 until a step
  // is captured.
  struct StepDelta {
    long step = -1;
    Json::Array opened, closed, sustainEnded;
    std::map<std::pair<std::string, std::string>, std::string> asserted;  // (machine, sequence) -> id
  };
  const StepDelta& last_delta() const { return delta_; }

private:
  struct PathEntry {
    std::string sequence;  // a flow K-line's entries name their sequence (reading 18)
    std::string event;
    long step = 0;
    bool milestone = false;
    Json outputs = Json::Array{};
  };
  // A K-line that asserted at the previous step: what a splice from it needs.
  struct Asserter {
    Stamp open;
    std::vector<PathEntry> path;
  };
  // K_i spliced into K_j at `step` on `cells`: K_i's open and its path through
  // step - 1 are kept, since K_i may close before K_j does.
  struct Splice {
    std::string from;
    std::string fromMachine, fromSequence, fromDomain;  // K_i's CES and its domain
    long step = 0;
    std::map<int, double> cells;
    Stamp fromOpen;
    std::vector<PathEntry> prefix;
  };
  struct Open {
    std::string id;          // assigned when its open boundary ticks
    std::string machine, sequence;
    std::string activator;   // the event id that activated what it holds first
    std::string kind = "episode";      // episode | flow
    int quietSteps = 3;                // a flow K-line's window
    int quiet = 0;                     // consecutive quiet steps (reading 17)
    std::vector<std::string> episodes; // a flow K-line's episodes (reading 19)
    std::string reason = "departure";  // departure | entry | continuation
    int rank = 3;            // processing order on its open step (reading 12)
    std::string continues;   // a continuation's predecessor
    // The K-lines spliced into this one, each at the first step it qualified
    // (SURFACE_SPEC "Splices", RealityEngine_CI#1103): written when it closes.
    std::vector<Splice> spliced;
    int maxSpan = 256;       // the window it opened under
    // Interest: the rest reference and the histogram (readings 1 and 2).
    long rest = -1;          // -1: null, the zero pair
    std::map<int, double> restIn, restOut;
    std::map<long, long> histIsre, histOsre;
    Stamp open;
    std::set<std::string> held;
    std::vector<PathEntry> path;
    std::string refusedBy;
    // Projected onto the focal machine, step by step: what a record carries
    // when the ring is gone (a shutdown).
    Json focalPairs = Json::Array{};
    Json focalActiveBefore = Json::Array{};
    Json focalHeldBefore = Json::Array{};
    RegionMapping input, output;
  };
  struct Sustain {
    std::string id, machine, sequence, event;
    long through = 0;
  };
  // A continuation, opened at the start of the next step holding what its
  // predecessor held (reading 3).
  struct Carry {
    std::string kind = "episode";
    std::string machine, sequence, reason, continues;
    std::set<std::string> held;
  };
  struct Closed {  // what a contributor search needs of a recently closed K-line
    std::string machine, sequence;
    long openStep = 0, closeStep = 0;
  };
  struct StepRecord {
    long step = 0;
    long long commit = 0;
    TrajectoryEntry isre, osre;
    std::vector<Op> ops;
    // Active lists of the machines whose list changed at this step (deltas).
    std::map<std::string, std::vector<ActiveEntry>> changed;
    // (machine, sequence) -> the K-line that asserted for it at this step.
    std::map<std::pair<std::string, std::string>, std::string> asserted;
    // machine -> (input, output) regions, as they stood
    std::map<std::string, std::pair<RegionMapping, std::optional<RegionMapping>>> regions;
    // machine name -> input vector and outputs at this step
    std::map<std::string, Vector> inputs;
    std::map<std::string, Json> outputs;
    // The held output regions after this step (#1134).
    std::vector<PerceptualSpaceRuntime::HeldSnapshot> held;
  };

  std::string instance_;
  Store store_;
  bool pendingStart_ = false;
  Tick tick_;
  Controls controls_;
  int longestPath_ = 7;
  std::string fingerprint_;
  long lastStep_ = -1;
  long long lastCommit_ = 0;
  StepDelta delta_;

  std::vector<Open> open_;
  std::vector<Sustain> sustain_;
  std::vector<Carry> carries_;
  std::map<std::string, Asserter> asserters_;
  std::map<std::string, std::string> domains_;  // machine name -> metadata.domain ("" undeclared)  // K-line id -> what it was at lastStep_
  bool baselineSet_ = false;
  // Each machine's settled pair (reading 15): absent is the zero pair.
  struct Rest { long step = -1; std::map<int, double> in, out; };
  std::map<std::string, Rest> rest_;
  std::map<std::string, Closed> closed_;
  std::vector<StepRecord> ring_;
  std::map<std::string, std::vector<ActiveEntry>> baseline_;  // before ring_.front()
  std::vector<PerceptualSpaceRuntime::HeldSnapshot> baselineHeld_;  // held before ring_.front() (#1134)
  // The held regions of `machines` after `step` (the newest ring record at or
  // before it, else the state before the ring), as heldBefore JSON.
  Json held_at(const std::set<std::string>& machines, long step) const;
  std::map<std::string, std::vector<ActiveEntry>> current_;   // after the last step

  Stamp stamp(long long lamport, long step, long long commit) const;
  std::vector<ActiveEntry> active_at(const std::string& machine, long step) const;
  const StepRecord* record_for(long step) const;
  static Json path_entry_json(const PathEntry& p);
  Json build_record(const Open& k, const std::string& outcome, const Json& reason, const Stamp& close,
                    const Json& difference, const std::string& subsumedBy, long sustainThrough,
                    bool ringAvailable) const;
  void trim_ring();
  // The splice records of K_j, closing with `outcome` at `close`, in order of
  // (step, from), each ticked after K_j's own record.
  void append_splices(std::vector<Json>& lines, const Open& kj, const std::string& outcome, const Stamp& close);
  void persist_step(std::vector<Json>& lines);
  Json checkpoint_json() const;
  static std::vector<ActiveEntry> actives_of(const Machine& m);
};

}  // namespace reality::kline
