#pragma once
// Runtime snapshots (RealityEngine_CI#287, phase 2; SURFACE_SPEC "K-lines and
// runtime snapshots": "The snapshot body", "Routes"). A snapshot is a K-line over
// retained steps plus what it takes to re-establish it on an engine holding the
// same corpus: re-snapshot/1, runtime-independent, digest over its JCS form.
//
// The retention here keeps, for every retained step (historyLimit), the active
// list after the step, its contributions and its clock, whether or not K-line
// capture is on (owner decision 4, 2026-11-24).

#include "reality/kline.hpp"
#include "reality/reality.hpp"

#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>

namespace reality::snapshot {

struct Retained {
  long step = 0;
  // The clock the step committed under: the instance that committed it and
  // its lamport (RealityEngine_CI#904).
  std::string instance;
  long long lamport = 0;
  TrajectoryEntry isre, osre;
  std::vector<kline::Op> ops;
  std::vector<kline::ActiveEntry> after;
  // The held output cells after the step (`heldAfter`, RealityEngine_CI#1108).
  std::vector<PerceptualSpaceRuntime::HeldSnapshot> heldAfter;
};

// The canonical `heldAfter` JSON: one entry per held region, ordered by
// (machine bytes, region offset), each {machine, region, latched: [[cell, value]]}.
Json held_json(const std::vector<PerceptualSpaceRuntime::HeldSnapshot>& held);
// A snapshot's `heldAfter`, parsed; absent or malformed entries are skipped.
std::vector<PerceptualSpaceRuntime::HeldSnapshot> parse_held(const Json& heldAfter);

// Every resident machine's active events, as active entries.
std::vector<kline::ActiveEntry> actives(const std::map<std::string, Machine>& running);
// The canonical active-list JSON: ordered by (machine, sequence, event) bytes.
Json actives_json(std::vector<kline::ActiveEntry> list);

// What a restore re-established (RealityEngine_CI#904): until the next step a
// capture returns it, so restore then capture is an identity. Its clocks keep
// the instance that committed those steps, which on a sandbox replica is the
// source, never the replica.
struct RestorePoint {
  Json kline;
  Json arbitration;
};

class Retention {
public:
  // At boot and after a reset: the state the first retained step starts from.
  void on_reset(const std::map<std::string, Machine>& running);
  void on_step(long step, const std::string& instance, long long lamport, const TrajectoryEntry* isre, const TrajectoryEntry* osre,
               const SimulationStep& sim, const std::map<std::string, Machine>& running, size_t limit,
               std::vector<PerceptualSpaceRuntime::HeldSnapshot> held = {});
  // After any restore: nothing retained, the live list is the base of the next
  // step, and the restored snapshot is the restore point until that step.
  void restore(std::vector<kline::ActiveEntry> live, Json kline, Json arbitration);
  const std::deque<Retained>& steps() const { return steps_; }
  const std::optional<RestorePoint>& restored() const { return restored_; }
  const Retained* at(long step) const;
  // The list before `step`: after step-1, or the base when it is the first.
  std::optional<std::vector<kline::ActiveEntry>> before(long step) const;

private:
  std::vector<kline::ActiveEntry> base_;
  bool baseSet_ = false;  // a restore sets it; otherwise the initial events at the first step
  std::deque<Retained> steps_;
  std::optional<RestorePoint> restored_;
};

struct Error {
  int status = 422;
  Json body;
};

struct CaptureRequest {
  std::optional<std::set<std::string>> scope;  // nullopt: the corpus
  bool scopeGiven = false;                      // the request named its scope ("corpus" or a list)
  std::optional<long> from, to;
  std::string fingerprint;
  size_t machines = 0;
  Json controls, machineControls, machineOverrides, arbitration;
  const std::map<std::string, Machine>* running = nullptr;
};

// The snapshot body, or why there is none (410, 422).
std::optional<Json> capture(const Retention& r, const CaptureRequest& req, Error& error);
// "sha256:<hex>" over the body without digest and the clocks' instance and lamport.
std::string digest_of(const Json& body);
// The id a snapshot is stored under: its digest's hex.
std::string id_of(const Json& body);

// A store that cannot answer now: Qdrant unreachable, or answering an error.
// The route answers 503 "snapshot store unavailable: <reason>" (#900).
struct StoreUnavailable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// A snapshot's state, cell -> value: the ISRE at span.to (SURFACE_SPEC "Nearest").
using State = std::map<long, double>;
State state_of(const Json& body);
// {length, nonZero: [{index, value}]} as a state; nullopt when malformed.
std::optional<State> parse_state(const Json& isre);
// The sparse dot product, over the cells both hold.
double score(const State& query, const State& state);

class Store {
public:
  // RE_SNAPSHOT_STORE: memory (default), file:<dir>, qdrant:<https url>, off.
  // An unusable value is off, with the reason in off_reason(); never a boot failure.
  static Store from_environment();
  bool enabled() const { return mode_ != Mode::Off; }
  std::string mode() const;
  const std::string& off_reason() const { return offReason_; }
  // These throw StoreUnavailable when a qdrant store cannot answer.
  void put(const std::string& id, const Json& body);
  std::optional<Json> get(const std::string& id) const;
  bool remove(const std::string& id);
  // {id, digest, scope, span, machines}, oldest first by clocks.to.lamport, then id.
  Json list() const;
  // {snapshots: [{id, score, scope, span, machines}]}: score > 0, highest first, then id.
  Json nearest(const State& query, std::size_t limit) const;

private:
  enum class Mode { Memory, File, Qdrant, Off };
  Mode mode_ = Mode::Memory;
  std::filesystem::path dir_;
  std::map<std::string, Json> memory_;
  // qdrant:<url> (#900): one collection, points filtered by this instance.
  std::string url_, collection_, instance_, offReason_;
  mutable bool collectionReady_ = false;
  Json qdrant(const std::string& method, const std::string& path, const Json& body) const;
  void ensure_collection() const;
  std::string point_id(const std::string& id) const;
  Json instance_filter() const;
  std::vector<Json> bodies() const;
};

}  // namespace reality::snapshot
