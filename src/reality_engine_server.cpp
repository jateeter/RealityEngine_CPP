#include "reality/acs_vote.hpp"
#include "reality/clone_space.hpp"
#include "reality/http.hpp"
#include "reality/instance_clock.hpp"
#include "reality/kline.hpp"
#include "reality/malloc_arenas.hpp"
#include "reality/snapshot.hpp"
#include "reality/participant_clock.hpp"
#include "reality/reality.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <condition_variable>
#include <functional>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <tuple>

using namespace reality;

namespace {
// GET /api/engine/steps/:n/pair window (RealityEngine_CI#375): the default and
// the largest a caller may ask for. SURFACE_SPEC.md states both.
constexpr long kStepPairDefaultTimeoutMs = 5000;
constexpr long kStepPairMaxTimeoutMs = 60000;
// GET /api/arbitration's window (RealityEngine_CI#296): the declared default
// and ceiling, from SURFACE_SPEC.md. The ceiling matches the trajectory
// capacity, the memory envelope every runtime already carries per step.
constexpr long kArbitrationWindowDefault = 1;
constexpr long kArbitrationWindowMax = 1024;

// Ascending (provider, originId, cesId, outputVectorId) -- the MEAN canonical
// order of ARBITER_CONTRACT.md 4, led by provider -- so a retained record lists
// the same contributions in the same order on every runtime (#296).
bool contribution_canonical_less(const Contribution& a, const Contribution& b) {
  return std::tie(a.provider, a.originId, a.cesId, a.outputVectorId) <
         std::tie(b.provider, b.originId, b.cesId, b.outputVectorId);
}

// Records as GET /api/arbitration lists them. `canonical` orders records by cell
// and contributions canonically, as the retention mode must; without it the
// legacy order is kept exactly.
Json::Array arbitration_records_json(std::vector<ArbitrationRecord> records, bool canonical) {
  auto emit = [](const Contribution& c) {
    return Json::Object{
        {"provider", c.provider},
        {"determinism", determinism_name(determinism_of(c.provider))},
        {"originId", c.originId},
        {"cesId", c.cesId.empty() ? Json{} : Json{c.cesId}},
        {"outputVectorId", c.outputVectorId.empty() ? Json{} : Json{c.outputVectorId}},
        {"ragStatusCode", c.ragStatusCode.empty() ? Json{} : Json{c.ragStatusCode}},
        {"value", c.value}};
  };
  if (canonical) {
    std::sort(records.begin(), records.end(),
              [](const ArbitrationRecord& a, const ArbitrationRecord& b) { return a.cell < b.cell; });
    for (auto& r : records) {
      std::sort(r.contributors.begin(), r.contributors.end(), contribution_canonical_less);
      std::sort(r.suppressed.begin(), r.suppressed.end(), contribution_canonical_less);
    }
  }
  Json::Array out;
  for (const auto& r : records) {
    Json::Array contributors, suppressed;
    for (const auto& c : r.contributors) contributors.push_back(emit(c));
    for (const auto& c : r.suppressed) suppressed.push_back(emit(c));
    out.push_back(Json::Object{
        {"instant", static_cast<double>(r.instant)},
        {"cell", static_cast<double>(r.cell)},
        {"rule", r.rule},
        {"resolved", r.resolved},
        {"contributors", contributors},
        {"suppressed", suppressed}});
  }
  return out;
}

// One retained step's arbitration (#296): its records and the clock it
// committed at (#600: lamport and commit).
struct RetainedArbitration {
  long long lamport = 0;
  long long commit = 0;
  std::vector<ArbitrationRecord> records;
};

// A non-negative integer with nothing after it, or -1.
long parse_step(const std::string& raw) {
  if (raw.empty() || !std::all_of(raw.begin(), raw.end(), [](unsigned char c) { return std::isdigit(c); }))
    return -1;
  try {
    return std::stol(raw);
  } catch (...) {
    return -1;
  }
}

class RealityService {
public:
  RealityService(const std::string& machinesDir, int vectorDimension, const LoadOptions& loadOpts = {})
      : dimension(vectorDimension), spaceRuntime(vectorDimension), perception(vectorDimension), machinesDirectory(machinesDir) {
    namespace fs = std::filesystem;
    std::cerr << "Reality Engine startup — machinesDir=" << machinesDir
              << " vectorDimension=" << vectorDimension
              << " strictSta=" << (loadOpts.strictSta ? "true" : "false") << "\n";

    if (!fs::exists(machinesDir)) {
      throw std::runtime_error("machine directory not found: " + machinesDir);
    }
    if (!fs::is_directory(machinesDir)) {
      throw std::runtime_error("machine path is not a directory: " + machinesDir);
    }

    size_t discovered = 0;
    for (const auto& p : fs::recursive_directory_iterator(machinesDir)) {
      if (p.path().extension() == ".json") ++discovered;
    }
    std::cerr << "Reality Engine machine discovery — jsonFiles=" << discovered << "\n";

    load_notification_allocation(machinesDir);
    auto loadedMachines = load_machines_from_directory(machinesDir, loadOpts);
    for (const auto& m : loadedMachines) add_machine(m);
    std::cerr << "Reality Engine machine registry — loaded=" << loadedMachines.size() << "\n";
  }

  void mount(http::Server& server) {
    if (phaseDetailEnv) spaceRuntime.set_phase_detail(true);
    // Every step and every reset runs with spaceRuntimeMutex held, so this
    // runs under it too: the completion and the pair become visible together.
    //
    // A committed step ticks the Lamport clock and is retained before the
    // completion is published, so an observer woken for step n finds n's
    // arbitration records already there (#296). A reset (-1) restarts the step
    // count and drops what was retained; the clock keeps its value.
    // Nothing here reads the store: it is read on demand, after the corpus has
    // loaded, by the first K-line route, captured step or budget change (owner
    // ruling 2026-12-02, SURFACE_SPEC "The K-line store"). Its budget warning
    // reaches /api/health once it has been read.
    klines = make_kline_tracker();
    spaceRuntime.onStepCommitted = [this](long step) {
      if (step >= 0) {
        // A committed step ticks commit and lamport together (#600).
        lastCommit = clock.commit_step();
        if (arbitrationRetention && arbitrationWindow > 0) {
          arbitrationSteps[step] = RetainedArbitration{lastCommit.lamport, lastCommit.commit, spaceRuntime.last_arbitration()};
          prune_arbitration_steps(step);
        }
      } else {
        arbitrationSteps.clear();
        // A reset releases every prepared re-deployment (SURFACE_SPEC "Re-deployment").
        std::lock_guard<std::mutex> lock(preparedMutex);
        prepared.clear();
      }
      // Snapshot retention (#287): every retained step's active list,
      // contributions and clock, whether or not K-line capture is on.
      if (step >= 0) {
        if (const SimulationStep* sim = spaceRuntime.committing_step())
          snapshotRetention.on_step(step, clock.instance(), lastCommit.lamport, spaceRuntime.last_isre(), spaceRuntime.last_osre(), *sim,
                                    spaceRuntime.running_machines(), spaceRuntime.history_limit(),
                                    spaceRuntime.held_snapshot());
      } else {
        snapshotRetention.on_reset(spaceRuntime.running_machines());
      }
      // K-lines that closed at this step are stored before its completion is
      // published (#603): the same place arbitration retention commits.
      capture_klines(step);
      // The step reports its corpus whatever capture says (#972), and the
      // re-deployments swapped in before it.
      if (step >= 0) {
        try { refresh_corpus_facts(); } catch (const std::exception& e) { kline_failed(e); }
        redeployedStep = step;
        redeployedAtStep = std::move(pendingRedeployed);
        pendingRedeployed.clear();
        std::stable_sort(redeployedAtStep.begin(), redeployedAtStep.end(), [](const Json& a, const Json& b) {
          return a.at("machine").as_string() < b.at("machine").as_string();
        });
      }
      completedStep = step;
      stepCommitted.notify_all();
    };
    server.sse("/api/engine/stream", sseHub);
    server.route("GET", "/", [](const http::Request&) {
      return ok(Json::Object{{"name", "Reality Engine"}, {"version", "1.0.0-cpp"}, {"status", "running"}});
    });
    server.route("GET", "/api", [](const http::Request&) {
      return ok(Json::Object{{"name", "Reality Engine"}, {"version", "1.0.0-cpp"}, {"status", "running"}});
    });
    // The participant clock on every request and outbound call
    // (RealityEngine_CI#600), shared with the PE (participant_clock.hpp).
    install_participant_clock(server, clock);
    // K-line routes (#603; SURFACE_SPEC "Routes"). Registered before the
    // parameterised one, which would otherwise take "open" and "stats" as ids.
    server.route("GET", "/api/klines/open", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      klines->begin_if_pending();
      return ok(klines->open_json());
    });
    server.route("GET", "/api/klines/stats", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      klines->begin_if_pending();
      return ok(klines->stats());
    });
    // ── Runtime snapshots (RealityEngine_CI#287; SURFACE_SPEC "Routes") ──
    // A store that cannot answer (Qdrant down or refusing, #900) is 503 on
    // that request alone.
    if (!snapshots.off_reason().empty()) std::cerr << snapshots.off_reason() << "\n";
    else if (snapshots.mode() == "qdrant") std::cerr << "Snapshot store: Qdrant (RE_SNAPSHOT_STORE)\n";
    auto store_guard = [](auto handler) {
      return [handler](const http::Request& req) {
        try {
          return handler(req);
        } catch (const snapshot::StoreUnavailable& e) {
          return http::error_response(std::string("snapshot store unavailable: ") + e.what(), 503);
        }
      };
    };
    server.route("POST", "/api/runtime/snapshot", store_guard([this](const http::Request& req) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      Json body = parse_body(req);
      std::optional<Json> snap;
      {
      snapshot::CaptureRequest cr;
      std::shared_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      const auto& running = spaceRuntime.running_machines();
      if (body.at("scope").is_array()) {
        std::set<std::string> names;
        for (const auto& n : body.at("scope").array()) names.insert(n.as_string());
        std::set<std::string> known;
        for (const auto& [_, m] : running) known.insert(m.name);
        for (const auto& n : names)
          if (!known.count(n)) return http::json_response(json::stringify(Json::Object{{"error", "no machine " + n}}), 422);
        cr.scope = names;
        cr.scopeGiven = true;
      } else if (body.at("scope").is_string() && body.at("scope").as_string() == "corpus") {
        cr.scopeGiven = true;
      } else if (!body.at("scope").is_null() && body.at("scope").as_string() != "corpus") {
        return http::json_response(json::stringify(Json::Object{{"error", "scope is \"corpus\" or a list of machine names"}}), 422);
      }
      for (const char* end : {"from", "to"}) {
        const Json& v = body.at(end);
        if (v.is_null()) continue;
        if (!v.is_number() || v.as_number() < 0 || v.as_number() != std::floor(v.as_number()))
          return http::json_response(json::stringify(Json::Object{{"error", std::string(end) + " is a step number"}}), 422);
        (std::string(end) == "from" ? cr.from : cr.to) = static_cast<long>(v.as_number());
      }
      refresh_corpus_facts();
      cr.fingerprint = corpusFingerprint;
      cr.machines = running.size();
      cr.running = &running;
      snapshot_state(cr);
      snapshot::Error error;
      snap = snapshot::capture(snapshotRetention, cr, error);
      if (!snap) return http::json_response(json::stringify(error.body), error.status);
      }
      // Outside the runtime lock: a Qdrant round trip never holds up a step.
      const std::string id = snapshot::id_of(*snap);
      snapshots.put(id, *snap);
      return ok(Json::Object{{"id", id}, {"digest", snap->at("digest")}, {"span", snap->at("kline").at("span")}});
    }));
    server.route("GET", "/api/runtime/snapshots", store_guard([this](const http::Request&) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      return ok(snapshots.list());
    }));
    server.route("GET", "/api/runtime/snapshot/:id", store_guard([this](const http::Request& req) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      auto snap = snapshots.get(req.pathParams.at("id"));
      if (!snap) return http::error_response("no snapshot " + req.pathParams.at("id"), 404);
      return ok(*snap);
    }));
    server.route("DELETE", "/api/runtime/snapshot/:id", store_guard([this](const http::Request& req) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      if (!snapshots.remove(req.pathParams.at("id")))
        return http::error_response("no snapshot " + req.pathParams.at("id"), 404);
      return ok(Json::Object{{"deleted", req.pathParams.at("id")}});
    }));
    server.route("POST", "/api/runtime/restore", store_guard([this](const http::Request& req) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      Json body = parse_body(req);
      Json snap;
      if (body.at("snapshot").is_object()) {
        snap = body.at("snapshot");
      } else if (body.at("id").is_string()) {
        auto stored = snapshots.get(body.at("id").as_string());
        if (!stored) return http::error_response("no snapshot " + body.at("id").as_string(), 404);
        snap = *stored;
      } else {
        return http::json_response(json::stringify(Json::Object{{"error", "body is {id} or {snapshot}"}}), 422);
      }
      if (snap.at("format").as_string() != "re-snapshot/1")
        return http::json_response(json::stringify(Json::Object{{"error", "unknown format"}}), 422);
      if (!snap.at("digest").is_string() || snapshot::digest_of(snap) != snap.at("digest").as_string())
        return http::json_response(json::stringify(Json::Object{{"error", "the digest does not match the body"}}), 422);
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      refresh_corpus_facts();
      const std::string expected = snap.at("corpus").at("fingerprint").as_string();
      if (expected != corpusFingerprint)
        return http::json_response(json::stringify(Json::Object{{"error", "corpus mismatch"}, {"expected", expected},
                                                                {"actual", corpusFingerprint}}), 409);
      std::string error;
      if (!restore_snapshot(snap, error))
        return http::json_response(json::stringify(Json::Object{{"error", error}}), 422);
      const Json& kl = snap.at("kline");
      const long step = kl.at("scope").is_string() ? static_cast<long>(kl.at("span").at("to").as_number()) : completedStep;
      return ok(Json::Object{{"digest", snap.at("digest")}, {"step", static_cast<double>(step)}});
    }));
    server.route("POST", "/api/runtime/snapshots/nearest", store_guard([this](const http::Request& req) {
      if (!snapshots.enabled()) return http::error_response("snapshots are disabled", 503);
      Json body = parse_body(req);
      auto query = snapshot::parse_state(body.at("isre"));
      if (!query)
        return http::json_response(json::stringify(Json::Object{{"error", "isre is {length, nonZero: [{index, value}]}"}}), 422);
      double limit = 5;
      if (!body.at("limit").is_null()) {
        limit = body.at("limit").as_number(-1);
        if (!body.at("limit").is_number() || limit < 1 || limit > 100 || limit != std::floor(limit))
          return http::json_response(json::stringify(Json::Object{{"error", "limit is a whole number from 1 to 100"}}), 422);
      }
      return ok(snapshots.nearest(*query, static_cast<std::size_t>(limit)));
    }));
    server.route("POST", "/api/klines/export", [this](const http::Request& req) {
      Json body = parse_body(req);
      std::set<std::string> outcomes, machinesSel;
      if (body.at("outcome").is_array())
        for (const auto& o : body.at("outcome").array()) outcomes.insert(o.as_string());
      if (body.at("machines").is_array())
        for (const auto& m : body.at("machines").array()) machinesSel.insert(m.as_string());
      const long long since = body.at("since").is_number() ? static_cast<long long>(body.at("since").as_number()) : 0;
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      http::Response r;
      r.status = 200;
      r.contentType = "application/x-ndjson";
      klines->begin_if_pending();
      r.body = klines->export_bundle(outcomes, since, machinesSel);
      return r;
    });
    server.route("GET", "/api/klines/:id", [this](const http::Request& req) {
      const std::string id = url_decode(req.pathParams.at("id"));
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      klines->begin_if_pending();
      if (auto rec = klines->get(id)) return ok(*rec);
      return http::error_response("no K-line " + id, 404);
    });
    server.route("GET", "/api/klines", [this](const http::Request& req) {
      auto q = [&](const char* key) -> std::optional<std::string> {
        auto it = req.queryParams.find(key);
        if (it == req.queryParams.end() || it->second.empty()) return std::nullopt;
        return url_decode(it->second);
      };
      const long since = parse_step(q("since").value_or("0"));
      const long limit = parse_step(q("limit").value_or("100"));
      if (since < 0 || limit < 0) return http::error_response("since and limit are non-negative integers", 400);
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      kline::ListFilter f;
      f.outcome = q("outcome");
      f.machine = q("machine");
      f.sequence = q("sequence");
      f.kind = q("kind");
      f.openReason = q("openReason");
      klines->begin_if_pending();
      return ok(klines->list(f, since, static_cast<int>(limit)));
    });
    server.route("GET", "/api/health", [this](const http::Request&) {
      // The K-line store's budget warnings, when there are any (SURFACE_SPEC
      // "The K-line store"): an unexported population is kept, never dropped,
      // and the engine says so here. The store still writes, so status stays.
      Json::Object body{
        {"status", "healthy"},
        {"timestamp", static_cast<double>(now_ms())},
        {"version", "1.0.0"}
      };
      if (klines) {
        Json::Array w;
        for (const auto& s : klines->health_warnings()) w.emplace_back(s);
        if (!w.empty()) body["warnings"] = w;
      }
      return ok(body);
    });
    server.route("GET", "/api/config", [this](const http::Request&) {
      // The dimension a caller asks for here is the width of the perceptual
      // space **as it stands**, not the seed the process was launched with.
      //
      // The two are not the same and were never meant to be. The launch value
      // seeds the space; PerceptualSpaceRuntime::add_machine then grows it to
      // fit every machine's declared mapping, which every runtime is required
      // to do. Seeded at 7680 against the full corpus this engine loads 1328
      // machines, 125 of them mapped at or above 7680, and its space ends at
      // 16944 — while this route reported 7680, because `dimension` is the
      // server's own member, set once from argv and never synced to the
      // runtime that actually owns the space.
      //
      // Nothing was broken by the growth; it is the reporting that was wrong,
      // and it was wrong in the direction that looks like a capacity problem.
      // A default launch read as cpp=7680, scala=7680, lsp=16944 — lsp being
      // the one runtime that reports its grown space — and that 2-1 split was
      // investigated as an engine disagreement and very nearly answered with a
      // harness change sizing the seed from the corpus. Reporting a
      // configuration input in a field that names a runtime fact is how a
      // measurement ends up describing the launch command
      // (RealityEngine_CI#422).
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      return ok(Json::Object{{"eventDimension", static_cast<double>(spaceRuntime.dimension())}, {"matchThreshold", matchThreshold}, {"qdrantUrl", qdrant_url()}, {"collectionName", collection_name()}});
    });
    // Read-only downward (SURFACE_SPEC, "PUT /api/config/dimension is read-only
    // downward"; RealityEngine_CI#425).
    //
    // This assigned the server's `dimension` seed member — which nothing reads
    // for the perceptual space — and answered `success: true`. So the control
    // reported that it had worked and changed nothing observable, which a
    // caller cannot tell from a write that took effect. All three runtimes had a
    // version of that: scala echoed the parameter without assigning anything,
    // and lsp set its state dimension unconditionally, shrinking below what the
    // corpus needs.
    //
    // Refused, never clamped. Applying the requirement instead of the requested
    // value would make the response disagree with the request while still
    // reporting success — the same shape as reporting a launch seed where a
    // runtime fact was asked for (#364).
    server.route("PUT", "/api/config/dimension", [this](const http::Request& req) {
      auto it = req.queryParams.find("dimension");
      if (it == req.queryParams.end() || it->second.empty())
        return http::error_response("dimension query parameter is required", 400);
      int requested = 0;
      try {
        requested = std::stoi(it->second);
      } catch (const std::exception&) {
        return http::error_response("dimension must be an integer", 400);
      }

      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const int required = spaceRuntime.required_dimension();
      const int current  = spaceRuntime.dimension();
      if (!spaceRuntime.widen_to(requested)) {
        // Name the bound that was violated. "Below the corpus requirement" and
        // "below the width already held" are different facts, and a caller can
        // only act on the one that applies to them.
        const std::string why =
            requested < required
                ? "the " + std::to_string(required) + " the resident corpus requires"
                : "the " + std::to_string(current) + " this engine already holds";
        return http::error_response(
            "dimension " + std::to_string(requested) + " is below " + why
            + "; the perceptual space is read-only downward", 400);
      }
      // The width the engine actually has, never the value asked for — those
      // differ whenever the space was already wider than the request.
      return ok(Json::Object{{"success", true},
                             {"dimension", static_cast<double>(spaceRuntime.dimension())},
                             {"requiredDimension", static_cast<double>(required)}});
    });
    server.route("PUT", "/api/config/threshold", [this](const http::Request& req) {
      auto it = req.queryParams.find("threshold");
      // A missing parameter changes nothing and answers the current value. A
      // value that is not wholly a finite number is a 400 and changes nothing:
      // std::stod alone threw on "high" (a 500) and stored 0.7 for "0.7abc"
      // (RealityEngine_CPP#180, SURFACE_SPEC.md § PUT /api/config/threshold).
      if (it != req.queryParams.end() && !it->second.empty()) {
        const auto parsed = http::parse_finite_number(it->second);
        if (!parsed) return http::error_response("threshold must be a number", 400);
        matchThreshold = *parsed;
      }
      return ok(Json::Object{{"success", true}, {"threshold", matchThreshold}});
    });
    server.route("POST", "/api/vectors/search", [this](const http::Request& req) {
      auto body = parse_body(req);
      auto query = json::to_numbers(body.at("vector"));
      int limit = static_cast<int>(body.at("limit").as_number(10));
      std::optional<double> threshold;
      if (body.at("threshold").is_number()) threshold = body.at("threshold").as_number();
      Json::Array results;
      std::lock_guard<std::mutex> lock(vectorMutex);
      for (const auto& [_, v] : vectorStore) {
        if (static_cast<int>(results.size()) >= limit) break;
        double score = cosine(query, searchable_vector_values(v));
        if (threshold && score < *threshold) continue;
        results.push_back(Json::Object{{"vector", v}, {"score", score}});
      }
      return ok(Json::Object{{"results", results}});
    });
    server.route("POST", "/api/vectors", [this](const http::Request& req) {
      Json vector = parse_body(req);
      std::string id = vector.at("id").as_string(make_id("vector"));
      vector.object()["id"] = id;
      std::lock_guard<std::mutex> lock(vectorMutex);
      vectorStore[id] = vector;
      return ok(Json::Object{{"success", true}, {"vector", vector}});
    });
    server.route("GET", "/api/vectors/:id", [this](const http::Request& req) {
      // Reads this runtime's own store. Ids are engine-scoped -- a document
      // posted here exists here and on no other engine -- so 404 means "this
      // engine does not hold it", which is the only thing this engine can
      // honestly say about an id (RealityEngine_CI#397).
      //
      // This used to return 200 with a fixed message for every id, including
      // ids that existed nowhere, so a caller read "not found" as "found".
      std::lock_guard<std::mutex> lock(vectorMutex);
      auto it = vectorStore.find(req.pathParams.at("id"));
      if (it == vectorStore.end()) return http::error_response("Vector not found", 404);
      return ok(Json::Object{{"vector", it->second}});
    });
    server.route("DELETE", "/api/vectors/:id", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(vectorMutex);
      vectorStore.erase(req.pathParams.at("id"));
      return ok(Json::Object{{"success", true}, {"id", req.pathParams.at("id")}});
    });
    server.route("POST", "/api/sequences/persist", [](const http::Request&) {
      return ok(Json::Object{{"success", true}});
    });
    server.route("GET", "/api/sequences", [this](const http::Request&) {
      Json::Array arr;
      std::lock_guard<std::mutex> lock(sequenceMutex);
      for (const auto& [_, s] : sequences) arr.push_back(s.to_json());
      return ok(Json::Object{{"sequences", arr}});
    });
    server.route("POST", "/api/sequences", [this](const http::Request& req) {
      auto body = parse_body(req);
      CriticalEventSequence seq = sequence_from_json(body);
      auto validation = seq.validate();
      if (!validation.first) return http::json_response(json::stringify(Json::Object{{"error", string_array(validation.second)}}), 400);
      std::lock_guard<std::mutex> lock(sequenceMutex);
      sequences[seq.id] = seq;
      return ok(Json::Object{{"success", true}, {"sequence", seq.to_json()}});
    });
    // Internal surface. Sequence ids are engine-scoped, like vector ids, so the
    // external read is the Manager's GET /api/engine/:id/sequences/:sequenceId
    // — a bare id here answers from whichever engine the caller reached
    // (RealityEngine_CI#397).
    server.route("GET", "/api/sequences/:id", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(sequenceMutex);
      auto it = sequences.find(req.pathParams.at("id"));
      if (it == sequences.end()) return http::error_response("Sequence not found", 404);
      return ok(Json::Object{{"sequence", it->second.to_json()}});
    });
    server.route("DELETE", "/api/sequences/:id", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(sequenceMutex);
      if (!sequences.erase(req.pathParams.at("id"))) return http::error_response("Sequence not found", 404);
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/sequences/:id/reset", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(sequenceMutex);
      auto it = sequences.find(req.pathParams.at("id"));
      if (it == sequences.end()) return http::error_response("Sequence not found", 404);
      it->second.reset();
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/sequences/:id/vectors", [this](const http::Request& req) {
      auto vector = vector_from_json(parse_body(req));
      std::lock_guard<std::mutex> lock(sequenceMutex);
      auto it = sequences.find(req.pathParams.at("id"));
      if (it == sequences.end()) return http::error_response("Sequence not found", 404);
      it->second.add_vector(vector);
      return ok(Json::Object{{"success", true}, {"vector", vector.to_json()}});
    });
    server.route("POST", "/api/engine/reset", [this](const http::Request& req) {
      // clearAudit — opt-in, default false (SURFACE_SPEC.md "Already-settled
      // instances", 2026-09-12). Absent or false, the re:SequenceObservation
      // ring buffer SURVIVES the reset, which is what every runtime already did,
      // so the default changes nothing. The audit trail is evidence and a rewind
      // of run state is not a reason to discard it.
      //
      // It has to be possible, though: the buffer is cumulative across every
      // drive a process serves, and a caller wanting a clean floor should not
      // have to subtract what was there before. Dynamic load/unload sharpens
      // that — a buffer holding observations of machines no longer resident
      // describes a corpus that is no longer there.
      //
      // Read from the query string or the JSON body: the resets are called both
      // ways across the harness and a caller should not have to know which.
      bool clearAudit = false;
      auto clearQuery = req.queryParams.find("clearAudit");
      if (clearQuery != req.queryParams.end()) {
        clearAudit = clearQuery->second == "true" || clearQuery->second == "1";
      } else if (!req.body.empty()) {
        try {
          Json body = json::parse(req.body);
          if (body.at("clearAudit").is_bool()) clearAudit = body.at("clearAudit").as_bool();
        } catch (...) {
          // A malformed body is not a reason to refuse the reset; the flag
          // simply stays at its default.
        }
      }

      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      for (auto& [_, m] : machines) m.reset();
      spaceRuntime.reset();
      perception.reset();
      if (clearAudit) spaceRuntime.semantic_audit().clear();
      return ok(Json::Object{{"success", true}, {"auditCleared", clearAudit}});
    });
    // Domain fail-safe vector (s_safe, GOV-R25; SURFACE_SPEC.md).
    server.route("GET", "/api/engine/failsafe", [this](const http::Request&) {
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      return ok(spaceRuntime.failsafe_json());
    });
    server.route("PUT", "/api/engine/failsafe", [this](const http::Request& req) {
      Json body;
      try {
        body = json::parse(req.body);
      } catch (...) {
        return http::error_response("Invalid JSON body", 400);
      }
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      auto [status, out] = spaceRuntime.set_failsafe(body);
      return status == 200 ? ok(out) : http::json_response(json::stringify(out), status);
    });
    server.route("POST", "/api/engine/failsafe/activate", [this](const http::Request& req) {
      std::string reason = "manual";
      if (!req.body.empty()) {
        try {
          Json body = json::parse(req.body);
          if (body.is_object()) {
            auto it = body.object().find("reason");
            if (it != body.object().end() && it->second.is_string() && !it->second.as_string().empty()) {
              reason = it->second.as_string();
            }
          }
        } catch (...) {
          return http::error_response("Invalid JSON body", 400);
        }
      }
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      auto [status, out] = spaceRuntime.activate_failsafe(reason);
      return status == 200 ? ok(out) : http::json_response(json::stringify(out), status);
    });
    server.route("POST", "/api/engine/failsafe/release", [this](const http::Request&) {
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      return ok(spaceRuntime.release_failsafe());
    });
    server.route("GET", "/api/engine/stats", [this](const http::Request&) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      return ok(Json::Object{{"stats", stats()}});
    });
    server.route("GET", "/api/runtime/metrics", [this](const http::Request&) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      return ok(Json::Object{{"stats", stats()}, {"domainWorkerPool", worker_pool_metrics_json()}});
    });
    server.route("GET", "/api/metrics", [this](const http::Request&) {
      // CES coverage telemetry + runtime gauges, Prometheus text format.
      // Metric names + labels match the established /api/metrics shape so one
      // scrape config covers both targets.
      std::string body;
      {
        std::shared_lock<std::shared_mutex> registryLock(registryMutex);
        std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
        // Stamp every line with runtime="cpp" so a single Prometheus scrape
        // config can drive a cross-runtime Grafana dashboard.
        body = spaceRuntime.ces_coverage().to_prometheus_text(machines, {{"runtime", "cpp"}});
        std::ostringstream extras;
        extras << "# HELP re_runtime_dimension Current dimension of the shared perceptual space.\n";
        extras << "# TYPE re_runtime_dimension gauge\n";
        extras << "re_runtime_dimension{runtime=\"cpp\"} " << spaceRuntime.dimension() << "\n";
        extras << "# HELP re_runtime_required_dimension Max(offset+length) across all registered machine mappings.\n";
        extras << "# TYPE re_runtime_required_dimension gauge\n";
        extras << "re_runtime_required_dimension{runtime=\"cpp\"} " << spaceRuntime.required_dimension() << "\n";
        extras << "# HELP re_runtime_mapping_version Monotonic version bumped on every add/remove_machine.\n";
        extras << "# TYPE re_runtime_mapping_version gauge\n";
        extras << "re_runtime_mapping_version{runtime=\"cpp\"} " << spaceRuntime.mapping_version() << "\n";
        // Where a step's time goes, by phase of the serialised region that runs
        // after the machine futures join. The OSRE build is ~86% of a step
        // (RealityEngine_CI#256); this is what says which part of it.
        //
        // Counters, not gauges: seconds accumulated and a step count, so
        // rate(_seconds_total) / rate(_steps_total) is the per-step cost and a
        // scrape that lands mid-step cannot report a partial figure as a level.
        // One metric with a phase label rather than twelve metric names, so a
        // dashboard can sum or break down without knowing the phase set.
        const auto& pt = spaceRuntime.phase_timings();
        extras << "# HELP re_step_phase_seconds_total Cumulative wall clock per phase of a step.\n";
        extras << "# TYPE re_step_phase_seconds_total counter\n";
        const std::pair<const char*, std::uint64_t> phases[] = {
            {"machine_join",   pt.machineJoinNs},
            {"coverage",       pt.coverageNs},
            {"merge_build",    pt.mergeBuildNs},
            {"merge_sort",     pt.mergeSortNs},
            {"fan_in",         pt.fanInNs},
            {"gather",         pt.gatherNs},
            {"resolve",        pt.resolveNs},
            {"commit",         pt.commitNs},
            {"event_bus",      pt.eventBusNs},
            {"space_copy",     pt.spaceCopyNs},
            {"active_regions", pt.activeRegionsNs},
        };
        // Sub-phases of merge_build, emitted only when the detail gate is on.
        // Absent rather than zero when off: a zero would read as "this costs
        // nothing", which is a claim, where absence is the truth — not measured.
        const std::pair<const char*, std::uint64_t> detailPhases[] = {
            {"merge_build.fold",           pt.foldNs},
            {"merge_build.machine_result", pt.machineResultNs},
            {"merge_build.governance",     pt.governanceNs},
            {"merge_build.coverage_paging", pt.coveragePagingNs},
            {"merge_build.merge_op",       pt.mergeOpNs},
        };
        extras << std::fixed << std::setprecision(9);
        for (const auto& [name, ns] : phases) {
          extras << "re_step_phase_seconds_total{runtime=\"cpp\",phase=\"" << name << "\"} "
                 << (static_cast<double>(ns) / 1e9) << "\n";
        }
        if (spaceRuntime.phase_detail()) {
          for (const auto& [name, ns] : detailPhases) {
            extras << "re_step_phase_seconds_total{runtime=\"cpp\",phase=\"" << name << "\"} "
                   << (static_cast<double>(ns) / 1e9) << "\n";
          }
        }
        // The five universal step phases (SURFACE_SPEC.md, "phaseDetail"), on
        // every runtime under the same names. Absent while the gate is off.
        if (spaceRuntime.phase_detail()) {
          static const char* stepPhases[5] = {"step.isre_capture", "step.compose", "step.resolve",
                                              "step.commit", "step.publish"};
          for (int k = 0; k < 5; ++k) {
            extras << "re_step_phase_seconds_total{runtime=\"cpp\",phase=\"" << stepPhases[k] << "\"} "
                   << (static_cast<double>(pt.stepPhaseNs[k]) / 1e9) << "\n";
          }
        }
        extras.unsetf(std::ios::fixed);
        if (spaceRuntime.phase_detail()) {
          extras << "# HELP re_step_phase_detail_steps_total Steps the universal step phases were measured over.\n";
          extras << "# TYPE re_step_phase_detail_steps_total counter\n";
          extras << "re_step_phase_detail_steps_total{runtime=\"cpp\"} " << pt.stepDetailSteps << "\n";
        }
        extras << "# HELP re_step_phase_detail Whether step phase timing (phaseDetail) is on.\n";
        extras << "# TYPE re_step_phase_detail gauge\n";
        extras << "re_step_phase_detail{runtime=\"cpp\"} " << (spaceRuntime.phase_detail() ? 1 : 0) << "\n";
        extras << "# HELP re_step_phase_steps_total Steps measured — the denominator for re_step_phase_seconds_total.\n";
        extras << "# TYPE re_step_phase_steps_total counter\n";
        extras << "re_step_phase_steps_total{runtime=\"cpp\"} " << pt.steps << "\n";
        body += extras.str();
      }
      http::Response r;
      r.status = 200;
      r.body = body;
      r.contentType = "text/plain; version=0.0.4; charset=utf-8";
      return r;
    });
    // Governance / paging contract resolver — identical wire shape to the
    // AI runtime.  Single source of truth for on-call routing.
    server.route("GET", "/api/governance/route", [this](const http::Request& req) {
      auto mid = req.queryParams.find("machineId");
      auto sid = req.queryParams.find("sequenceId");
      auto vQ  = req.queryParams.find("values");
      if (mid == req.queryParams.end() || sid == req.queryParams.end() || vQ == req.queryParams.end()) {
        return http::error_response("machineId, sequenceId, and values query parameters are required", 400);
      }
      std::vector<double> values;
      std::stringstream ss(vQ->second);
      std::string tok;
      while (std::getline(ss, tok, ',')) {
        try { values.push_back(std::stod(tok)); } catch (...) { /* skip */ }
      }
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      auto it = machines.find(mid->second);
      if (it == machines.end()) return http::error_response("Machine not found: " + mid->second, 404);
      auto decision = resolve_governance(it->second, sid->second, values);
      if (!decision) {
        return http::error_response(
          "No triggerConfig rule matches (sequenceId=" + sid->second + ", values=" + vQ->second + ")", 404);
      }
      return ok(Json::Object{{"success", true}, {"decision", to_json(*decision)}});
    });
    server.route("GET", "/api/runtime/vector-space", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      return ok(Json::Object{
        {"dimension", static_cast<double>(spaceRuntime.dimension())},
        {"requiredDimension", static_cast<double>(spaceRuntime.required_dimension())},
        {"encoding", "dense-float64-clamped-0-1"},
        {"mappingVersion", static_cast<double>(spaceRuntime.mapping_version())}
      });
    });
    server.route("GET", "/api/runtime/storage-footprint", [this](const http::Request&) {
      return ok(storage_footprint_json());
    });
    server.route("GET", "/api/runtime/options", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      return ok(runtime_options());
    });
    server.route("PATCH", "/api/runtime/options", [this](const http::Request& req) {
      auto body = parse_body(req);
      // Validate historyLimit before mutating any option so a refused PATCH
      // changes nothing, matching PUT /api/engine/config/historyLimit (#206).
      if (body.is_object() && body.object().count("historyLimit")) {
        const Json& v = body.at("historyLimit");
        if (!v.is_number() || !std::isfinite(v.as_number()) || v.as_number() < 0 ||
            v.as_number() != std::floor(v.as_number())) {
          return http::error_response("historyLimit requires a non-negative whole-number value", 400);
        }
      }
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      if (body.is_object() && body.object().count("historyLimit")) {
        spaceRuntime.set_history_limit(static_cast<size_t>(body.at("historyLimit").as_number()));
      }
      if (body.at("includeMachineResults").is_bool()) includeMachineResultsDefault = body.at("includeMachineResults").as_bool();
      if (body.at("includePerceptualSpace").is_bool()) includePerceptualSpaceDefault = body.at("includePerceptualSpace").as_bool();
      if (body.at("includeActiveRegions").is_bool()) includeActiveRegionsDefault = body.at("includeActiveRegions").as_bool();
      // No lock here: the handler already holds spaceRuntimeMutex above, and
      // std::mutex is not recursive — re-locking it on this thread deadlocks the
      // request. Every other option on this route is set under that same lock.
      if (body.at("phaseDetail").is_bool()) spaceRuntime.set_phase_detail(body.at("phaseDetail").as_bool());
      return ok(runtime_options());
    });
    // ── /api/engine/config — one pathway for every runtime control ──────
    //
    // SURFACE_SPEC.md, "/api/engine/config". Controls are declared there, not
    // here: name, scope and default all come from the specification so three
    // runtimes cannot each pick a reasonable value and disagree, which is how
    // historyLimit became 256/250/1000 across the three.
    //
    // Emitted sorted by name. A set walked in each runtime's own iteration
    // order reports the same content three ways and no comparison finds a
    // majority (#197) — and this surface exists precisely to be compared.
    server.route("GET", "/api/engine/config", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      Json::Array controls;
      for (const auto& c : engine_controls()) controls.push_back(c.read());
      return ok(Json::Object{{"controls", controls}});
    });
    server.route("GET", "/api/engine/config/:control", [this](const http::Request& req) {
      const auto& name = req.pathParams.at("control");
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      for (const auto& c : engine_controls())
        if (c.name == name) return ok(c.read());
      return http::error_response("Unknown control: " + name, 404);
    });
    server.route("PUT", "/api/engine/config/:control", [this](const http::Request& req) {
      const auto& name = req.pathParams.at("control");
      auto body = parse_body(req);
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      for (const auto& c : engine_controls()) {
        if (c.name != name) continue;
        std::string error;
        int status = 400;
        if (!c.write(body, error, status)) return http::error_response(error, status);
        return ok(c.read());
      }
      return http::error_response("Unknown control: " + name, 404);
    });
    server.route("DELETE", "/api/engine/config/:control", [this](const http::Request& req) {
      const auto& name = req.pathParams.at("control");
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      for (const auto& c : engine_controls()) {
        if (c.name != name) continue;
        // "Restore the declared default", not "remove the control". Controls
        // are fixed by the specification and cannot be created or destroyed
        // here.
        c.reset();
        return ok(c.read());
      }
      return http::error_response("Unknown control: " + name, 404);
    });
    // ── Clone and recycle (SURFACE_SPEC.md, "Cloneable machines") ─────────
    //
    // One clone per dispatch envelope, at the template's initial state, in the
    // lowest free 64-cell block of the clone band. The checks run in the
    // specification's order, so two engines refusing the same request refuse
    // it with the same status.
    server.route("POST", "/api/engine/clone/machine/:machineId", [this](const http::Request& req) {
      const std::string machineId = url_decode(req.pathParams.at("machineId"));
      auto query = [&](const char* key) {
        auto it = req.queryParams.find(key);
        return it == req.queryParams.end() ? std::string() : url_decode(it->second);
      };
      const std::string asset = query("asset");
      const std::string envelope = query("envelope");
      // Replica clone (SURFACE_SPEC "Replica clone: no asset, no envelope";
      // RealityEngine_CI#935): with neither driver the machine is cloned for
      // another instance, a sandbox replica. Nothing is registered, allocated
      // or counted here, no cloneable gate applies, and the answer is the
      // declared form exactly as the corpus fingerprint hashes it.
      if (asset.empty() && envelope.empty()) {
        std::shared_lock<std::shared_mutex> registryLock(registryMutex);
        std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
        auto it = machines.find(machineId);
        if (it == machines.end()) return http::error_response("Machine not found", 404);
        const Machine& m = it->second;
        const Json declared = m.declared.is_object() ? m.declared : Json(Json::Object{{"name", m.name}});
        Json::Object body{{"replica", true},
                          {"machineId", machineId},
                          {"engineInstance", engineInstance.empty() ? Json(nullptr) : Json(engineInstance)},
                          {"name", m.name},
                          {"sha256", kline::sha256_hex(kline::jcs(declared))},
                          {"declared", declared}};
        if (m.cloneOf) {
          Json::Object held{{"assetId", m.assetId}, {"envelopeId", m.envelopeId}, {"cloneOf", *m.cloneOf},
                            {"cloneId", machineId}};
          if (const clones::Clone* c = cloneSpace.by_id(machineId))
            held["generation"] = static_cast<double>(c->generation);
          body["asset"] = held;
        }
        return ok(body);
      }
      if (asset.empty() || envelope.empty())
        return http::error_response("asset and envelope go together: give both, or neither for a replica clone", 400);

      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      auto it = machines.find(machineId);
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      const Machine& tmpl = it->second;
      if (tmpl.cloneOf) return refused(400, "a clone is not cloneable", Json::Object{{"reason", "clone"}});
      const clones::Verdict verdict = clones::assess(tmpl, clones::bus_target_files(machines));
      if (!verdict.cloneable)
        return refused(400, "machine is not cloneable", Json::Object{{"reason", verdict.reason}});
      if (engineInstance.empty()) return http::error_response("engine launched without an INSTANCE_ID", 409);
      if (const clones::Clone* held = cloneSpace.by_envelope(envelope)) {
        if (held->machineId == machineId) return ok(held->to_json());  // a retried dispatch
        return http::error_response("envelope " + envelope + " holds a clone of another machine", 409);
      }
      if (cloneSpace.live_of(machineId) >= cloneMaxActive)
        return http::error_response("template is at clone.maxActive", 409);
      const auto block = cloneSpace.lowest_free_block();
      if (!block) return http::error_response("the clone band has no free block", 409);

      clones::Clone c;
      c.cloneId = machineId + "." + engineInstance + "." + envelope;
      c.machineId = machineId;
      c.engineInstance = engineInstance;
      c.envelopeId = envelope;
      c.assetId = asset;
      c.block = *block;
      c.generation = cloneSpace.generation(*block);
      c.inputLength = tmpl.perceptualMapping->input.length;
      c.outputLength = tmpl.perceptualMapping->output.length;
      c.fanoutLength = verdict.folded;

      // The template as declared: the registry copy is never stepped, and
      // reset() makes the initial state explicit rather than inherited.
      Machine clone = tmpl;
      clone.reset();
      clone.id = c.cloneId;
      clone.sourceFile.clear();
      // The registry copy is transition-inhibited by construction (only the
      // runtime copy steps); a clone starts as a fresh, uninhibited machine.
      clone.transitionsInhibited = false;
      clone.cloneOf = machineId;
      clone.assetId = asset;
      clone.envelopeId = envelope;
      clone.perceptualMapping->input = c.input();
      clone.perceptualMapping->output = c.output();
      add_machine(clone);
      cloneSpace.add(c);
      return http::json_response(json::stringify(c.to_json()), 201);
    });
    server.route("POST", "/api/engine/recycle/machine/:cloneId", [this](const http::Request& req) {
      const std::string cloneId = url_decode(req.pathParams.at("cloneId"));
      auto g = req.queryParams.find("generation");
      long generation = 0;
      if (g == req.queryParams.end() || !parse_whole(g->second, generation))
        return http::error_response("generation is required, as an integer", 400);
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const clones::Clone* c = cloneSpace.by_id(cloneId);
      if (!c) return http::error_response("No live clone " + cloneId, 404);
      if (c->generation != generation)
        return refused(409, "generation is not the clone's", Json::Object{{"generation", static_cast<double>(c->generation)}});
      const clones::Clone freed = *c;
      remove_machine(cloneId);
      const long next = cloneSpace.recycle(cloneId);
      return ok(Json::Object{
        {"cloneId", cloneId},
        {"block", Json::Object{{"index", static_cast<double>(freed.block)}, {"offset", static_cast<double>(freed.offset())},
                               {"length", static_cast<double>(clones::kBlockCells)}}},
        {"generation", static_cast<double>(next)}});
    });
    server.route("GET", "/api/engine/clones", [this](const http::Request&) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      Json::Array out;
      for (const auto& c : cloneSpace.live()) out.push_back(c.to_json());
      return ok(Json::Object{{"clones", out}});
    });
    server.route("GET", "/api/engine/active", [this](const http::Request&) { return ok(Json::Object{{"activeEvents", active_vectors_json()}}); });
    server.route("GET", "/api/engine/history", [this](const http::Request& req) {
      int limit = 0;
      auto it = req.queryParams.find("limit");
      if (it != req.queryParams.end() && !it->second.empty()) limit = std::stoi(it->second);
      Json::Array arr;
      std::lock_guard<std::mutex> lock(historyMutex);
      int count = 0;
      for (const auto& item : engineHistory) {
        if (limit > 0 && count++ >= limit) break;
        arr.push_back(item);
      }
      return ok(Json::Object{{"history", arr}});
    });
    // Trajectory histories — SURFACE_SPEC.md, "Trajectory histories".
    // Ascending stepNumber. `from` selects the first stepNumber to include,
    // `limit` caps the entries returned from there; both default to the whole
    // history. A comparison walks these by index across engines and reports
    // the first disagreement, so the window has to be selectable by step
    // rather than by recency.
    auto trajectory_route = [this](std::vector<TrajectoryEntry> (PerceptualSpaceRuntime::*source)() const) {
      return [this, source](const http::Request& req) {
        long from = 0;
        size_t limit = 0;
        auto fromIt = req.queryParams.find("from");
        if (fromIt != req.queryParams.end() && !fromIt->second.empty()) from = std::stol(fromIt->second);
        auto limitIt = req.queryParams.find("limit");
        if (limitIt != req.queryParams.end() && !limitIt->second.empty())
          limit = static_cast<size_t>(std::max(0L, std::stol(limitIt->second)));
        Json::Array arr;
        // Under the step lock: the histories are appended by the step, and a
        // copy taken without it raced the append (RealityEngine_CI#375).
        std::vector<TrajectoryEntry> entries;
        {
          std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
          entries = (spaceRuntime.*source)();
        }
        for (const auto& entry : entries) {
          if (entry.stepNumber < from) continue;
          if (limit > 0 && arr.size() >= limit) break;
          arr.push_back(to_json(entry));
        }
        return ok(Json::Object{{"history", arr}});
      };
    };
    server.route("GET", "/api/engine/osre-history", trajectory_route(&PerceptualSpaceRuntime::osre_history));
    server.route("GET", "/api/engine/isre-history", trajectory_route(&PerceptualSpaceRuntime::isre_history));
    // The step completion point (RealityEngine_CI#375, SURFACE_SPEC.md "Step
    // completion"): the (ISRE, OSRE) pair for step n, waiting up to timeoutMs.
    // wait_for releases spaceRuntimeMutex while it waits, so the step being
    // waited for can run, and re-acquires it to read the pair it committed.
    server.route("GET", "/api/engine/steps/:n/pair", [this](const http::Request& req) {
      long n = -1;
      long timeoutMs = kStepPairDefaultTimeoutMs;
      try {
        size_t used = 0;
        const std::string& raw = req.pathParams.at("n");
        n = std::stol(raw, &used);
        if (used != raw.size()) n = -1;
      } catch (...) {
        n = -1;
      }
      if (n < 0) return http::error_response("step must be a non-negative integer", 400);
      auto timeoutIt = req.queryParams.find("timeoutMs");
      if (timeoutIt != req.queryParams.end()) {
        try {
          size_t used = 0;
          timeoutMs = std::stol(timeoutIt->second, &used);
          if (used != timeoutIt->second.size()) timeoutMs = -1;
        } catch (...) {
          timeoutMs = -1;
        }
      }
      if (timeoutMs < 0 || timeoutMs > kStepPairMaxTimeoutMs)
        return http::error_response("timeoutMs must be an integer in [0, " + std::to_string(kStepPairMaxTimeoutMs) + "]", 400);
      std::unique_lock<std::mutex> lock(spaceRuntimeMutex);
      if (!stepCommitted.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return completedStep >= n; }))
        return http::error_response("step " + std::to_string(n) + " not resolved within " + std::to_string(timeoutMs) + " ms", 408);
      auto find = [n](const std::vector<TrajectoryEntry>& history) -> const TrajectoryEntry* {
        for (const auto& entry : history)
          if (entry.stepNumber == n) return &entry;
        return nullptr;
      };
      const auto isreHistory = spaceRuntime.isre_history();
      const auto osreHistory = spaceRuntime.osre_history();
      const TrajectoryEntry* isre = find(isreHistory);
      const TrajectoryEntry* osre = find(osreHistory);
      if (!isre || !osre)
        return http::error_response("step " + std::to_string(n) + " is no longer retained", 410);
      return ok(Json::Object{{"stepNumber", static_cast<double>(n)}, {"isre", to_json(*isre)}, {"osre", to_json(*osre)}});
    });
    server.route("POST", "/api/engine/process", [this](const http::Request& req) {
      auto body = parse_body(req);
      // A vote (SURFACE_SPEC 1.7.0, RealityEngine_CI#1175) commits nothing: it
      // takes no lock, records no history and touches no machine.
      if (body.is_object() && body.object().count("acsVote")) {
        for (const char* k : {"vector", "sparseVector", "domainVectors"})
          if (body.object().count(k)) return http::error_response(std::string("a vote (acsVote) carries no ") + k, 400);
        if (!acsVoter.voter) return http::error_response("this instance cannot vote: " + acsVoter.error, 503);
        std::optional<acs::VoteError> err;
        Json verdict = acsVoter.voter->vote(body.at("acsVote"), err);
        if (err) return http::error_response(err->message, err->status);
        return ok(Json::Object{{"result", Json::Object{{"acsVerdict", verdict}}}});
      }
      auto vec = json::to_numbers(body.at("vector"));
      Json::Array outputs;
      // Runs against the RUNTIME's machines, not the machine registry's.
      //
      // This walked `machines` — the server's machine registry — whose copies carry
      // transitionsInhibited, so every one returned the shape of a machine that
      // matched nothing and this route could never emit an output. LSP and
      // Scala both return 167 on the input that returned 0 here
      // (RealityEngine_CI#254).
      //
      // process_across_machines also supplies the two properties the contract
      // asks for and the serial loop did not: one atomic collection of the
      // machine set, and machine-level parallelism over it.
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      for (auto& item : spaceRuntime.process_across_machines(vec)) {
        auto jsonVal = to_json(item.machineOutput);
        jsonVal.object()["mergedOutput"] = item.mergedOutput ? Json(json::numbers(*item.mergedOutput)) : Json(nullptr);
        outputs.push_back(std::move(jsonVal));
      }
      auto result = Json::Object{{"inputEvent", json::numbers(vec)}, {"timestamp", static_cast<double>(now_ms())}, {"outputs", outputs}};
      record_engine_history(Json::Object{{"type", "engine-process"}, {"result", result}});
      return ok(Json::Object{{"result", result}});
    });
    server.route("POST", "/api/perception/observe", [](const http::Request& req) {
      auto body = parse_body(req);
      auto data = json::to_numbers(body.at("data"));
      return ok(Json::Object{
        {"success", true},
        {"inputEvent", json::numbers(data)},
        {"transformations", Json::Array{}},
        {"processingTimestamp", static_cast<double>(now_ms())}
      });
    });
    server.route("POST", "/api/sampler/start", [this](const http::Request& req) {
      auto body = parse_body(req);
      samplerRunning = true;
      samplerStrategy = body.at("strategy").as_string("manual");
      samplerIntervalMs = static_cast<long>(body.at("intervalMs").as_number(0));
      return ok(Json::Object{{"success", true}, {"stats", sampler_stats()}});
    });
    server.route("POST", "/api/sampler/stop", [this](const http::Request&) {
      samplerRunning = false;
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/sampler/sample", [this](const http::Request& req) {
      auto body = parse_body(req);
      ++samplerSampleCount;
      auto data = json::to_numbers(body.at("data"));
      Json result = Json::Object{{"inputEvent", json::numbers(data)}, {"processingTimestamp", static_cast<double>(now_ms())}};
      return ok(Json::Object{{"success", true}, {"result", result}});
    });
    server.route("GET", "/api/sampler/stats", [this](const http::Request&) {
      return ok(Json::Object{{"stats", sampler_stats()}});
    });
    server.route("GET", "/api/machines", [this](const http::Request&) {
      Json::Array arr;
      // The operational machine corpus: what the Reality Engine is running.
      //
      // This served the server's machine registry, which holds machines as
      // declared and is never stepped — and, since machine registry copies became
      // transition-inhibited, can never advance at all. Both membership and
      // runtime state
      // now come from the spaceRuntime, because "what was loaded" and "what is
      // running" are different questions and this endpoint is the second one.
      //
      // The summary form carries no per-vector activation, so this is not the
      // list form of #37 or #58; per-Reality-Event state is served by
      // /api/machines/:id and /api/engine/active, both of which already read
      // the spaceRuntime. What it does carry that is runtime-mutable is
      // `arbiterRule`, `outputMergeTransformation` and `outputMergeLocked`.
      // Those are retuned through set_output_merge_transformation, which has to
      // write both copies "so a read of either agrees" — a correctness
      // property maintained by convention. Reading the running machine here
      // makes the answer authoritative instead of dependent on that convention
      // holding at every future call site.
      //
      // Adding live activation to this payload would be a cross-runtime
      // contract change: LSP and Scala return the same summary shape, and a
      // field added here alone is the divergence class #176 and #197 were about.
      //
      // Every resident machine is listed (RealityEngine_CPP#163, SURFACE_SPEC.md
      // "POST /api/machines always ingests"). A machine with no
      // perceptualMapping is ingested and resident but never enters the
      // spaceRuntime, so it is listed from its machine registry copy, the same
      // fallback GET /api/machines/:id uses. Listing the spaceRuntime alone
      // omitted it here while LSP and Scala listed it, and a caller finding
      // machines through this list could not find, or delete, it.
      //
      // Lock order matches GET /api/machines/:id: machine registry, then spaceRuntime.
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      std::map<std::string, Machine> resident = spaceRuntime.running_machines();
      for (const auto& [id, m] : machines) resident.emplace(id, m);
      for (const auto& m : machines_in_canonical_order(resident)) {
        arr.push_back(m.to_json());
      }
      return ok(Json::Object{{"machines", arr}});
    });
    // Cloneable machines (SURFACE_SPEC.md, "Cloneable machines"). Registered
    // ahead of /api/machines/:id: routes match in registration order, and
    // "cloneable" would otherwise be read as a machine id.
    //
    // Assessed on every read against the machines registered now, which is the
    // specification's reassessment on every POST, PUT and DELETE without a
    // second copy of the verdicts to keep in step.
    server.route("GET", "/api/machines/cloneable", [this](const http::Request&) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      return ok(clones::listing(machines));
    });
    server.route("GET", "/api/machines/:id", [this](const http::Request& req) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      // Prefer the spaceRuntime's copy: add_machine registers the machine twice,
      // here and in the spaceRuntime, and only the spaceRuntime's is stepped. Serving
      // this from the machine registry reported every Reality Event with its initial
      // isActive however far the machine had advanced, so activation could not
      // be observed from outside the process — a machine firing on every step
      // still read as holding only its initial REs (#37).
      //
      // The machine registry copy remains the fallback for a machine the spaceRuntime does
      // not hold, which is any machine without a perceptualMapping.
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      if (const Machine* live = spaceRuntime.running_machine(req.pathParams.at("id")))
        return ok(Json::Object{{"machine", live->to_json(true)}});
      return ok(Json::Object{{"machine", it->second.to_json(true)}});
    });
    server.route("GET", "/api/buses/semantic", [this](const http::Request&) {
      try {
        return ok(load_semantic_bus_registry());
      } catch (const std::exception& e) {
        return http::error_response(std::string("semantic bus registry unavailable: ") + e.what(), 404);
      }
    });
    server.route("GET", "/api/buses/semantic/:id", [this](const http::Request& req) {
      try {
        Json registry = load_semantic_bus_registry();
        const std::string id = req.pathParams.at("id");
        const Json& buses = registry.at("semanticBuses");
        if (buses.is_array()) {
          for (const Json& bus : buses.array()) {
            if (bus.at("id").as_string() == id) return ok(Json::Object{{"bus", bus}});
          }
        }
        return http::error_response("Semantic bus not found", 404);
      } catch (const std::exception& e) {
        return http::error_response(std::string("semantic bus registry unavailable: ") + e.what(), 404);
      }
    });
    // A body this route cannot parse is the caller's error, not the server's.
    // Unhandled, the parse throws and http.cpp's catch-all answers 500 — which
    // tells a caller to retry something that will never succeed, and puts a
    // client mistake in the server's error budget. 400 with the parse message
    // says what to change (RealityEngine_CI#419).
    server.route("POST", "/api/machines", [this](const http::Request& req) {
      Machine m;
      try {
        m = load_machine_from_json_string(req.body);
      } catch (const NotDisjoint& e) {
        return not_disjoint(e);
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 400);
      }
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      // A corpus-declared id is kept when no resident machine holds it, and
      // minted otherwise (SURFACE_SPEC, "POST /api/machines keeps a declared
      // id"; owner decision 2026-10-18). The loader minted for every POST, while
      // LSP kept the declared id, so a machine loaded at runtime had a different
      // identity on each engine and the byte-equivalence surfaces diverged.
      if (const std::string declared = declared_machine_id(req.body);
          !declared.empty() && machines.find(declared) == machines.end()) {
        m.id = declared;
      }
      // Always ingests. A resident name is versioned and reallocated rather
      // than rejected or replaced — this used to mint a fresh id and keep the
      // requested name, so two resident machines answered to one name and a
      // caller's bad retry became corrupted engine state (#357).
      const bool versioned = version_on_conflict(m);
      add_machine(m);
      // The machine AS INGESTED, not as requested: versioned name, minted id,
      // allocated regions. A caller has no other way to learn what it received.
      return ok(Json::Object{{"success", true},
                             {"versioned", versioned},
                             {"machine", m.to_json(true)}});
    });
    server.route("PUT", "/api/machines/:id", [this](const http::Request& req) {
      Machine m;
      try {
        m = load_machine_from_json_string(req.body, req.pathParams.at("id"));
      } catch (const NotDisjoint& e) {
        return not_disjoint(e);
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 400);
      }
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      if (cloneSpace.is_clone(req.pathParams.at("id"))) return clone_refused();
      // A replaced corpus machine keeps its file: the id names the same machine.
      if (auto old = machines.find(req.pathParams.at("id")); old != machines.end()) m.sourceFile = old->second.sourceFile;
      remove_machine(req.pathParams.at("id"));
      add_machine(m);
      return ok(Json::Object{{"success", true}, {"machine", m.to_json(true)}});
    });
    server.route("PATCH", "/api/machines/:id", [this](const http::Request& req) {
      auto body = parse_body(req);
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      if (cloneSpace.is_clone(it->first)) return clone_refused();
      // Copy the runtime's live machine when resident so we do not inherit
      // transitionsInhibited from the machine registry copy (#181).
      const Machine* live = spaceRuntime.running_machine(it->first);
      Machine updated = live ? *live : it->second;
      updated.transitionsInhibited = false;
      if (body.at("name").is_string()) updated.name = body.at("name").as_string();
      if (body.at("description").is_string()) updated.description = body.at("description").as_string();
      if (body.at("metadata").is_object()) {
        for (const auto& [k, v] : body.at("metadata").object()) updated.metadata[k] = v;
      }
      remove_machine(req.pathParams.at("id"));
      add_machine(updated);
      return ok(Json::Object{{"success", true}, {"machine", updated.to_json(true)}});
    });
    // Re-deployment (SURFACE_SPEC "Re-deployment", RealityEngine_CI#972):
    // prepare a new form off the step path, then swap it in between steps with
    // its activity taken from the live machine.
    server.route("POST", "/api/machines/:id/prepare", [this](const http::Request& req) {
      auto body = parse_body(req);
      if (!body.at("form").is_object()) return http::error_response("body needs a form", 400);
      std::string id;
      std::string from;
      std::string liveName;
      {
        std::shared_lock<std::shared_mutex> registryLock(registryMutex);
        id = resolve_machine_id(req.pathParams.at("id"));
        if (id.empty()) return http::error_response("Machine not found", 404);
        if (cloneSpace.is_clone(id)) return clone_refused();
        const Machine& live = machines.at(id);
        liveName = live.name;
        from = kline::sha256_hex(kline::jcs(live.declared));
      }
      Machine m;
      try {
        m = load_machine_from_json_string(json::stringify(body.at("form")), id);
      } catch (const NotDisjoint& e) {
        return not_disjoint(e);
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 400);
      }
      if (m.name != liveName)
        return http::error_response("a re-deployment keeps the machine's name", 422);
      if (!m.perceptualMapping) return http::error_response("a re-deployed machine needs a perceptualMapping", 400);
      const std::string digest = kline::sha256_hex(kline::jcs(m.declared));
      {
        // The same notification cell as the live machine: the name is unchanged.
        std::shared_lock<std::shared_mutex> registryLock(registryMutex);
        add_notification(m);
      }
      std::lock_guard<std::mutex> lock(preparedMutex);
      auto& held = prepared[id];
      if (std::none_of(held.begin(), held.end(), [&](const auto& p) { return p.first == digest; }))
        held.emplace_back(digest, std::move(m));
      return ok(Json::Object{{"success", true}, {"machine", liveName}, {"from", from}, {"digest", digest}});
    });
    server.route("GET", "/api/machines/:id/prepared", [this](const http::Request& req) {
      std::shared_lock<std::shared_mutex> registryLock(registryMutex);
      const std::string id = resolve_machine_id(req.pathParams.at("id"));
      if (id.empty()) return http::error_response("Machine not found", 404);
      Json::Array digests;
      {
        std::lock_guard<std::mutex> lock(preparedMutex);
        if (auto it = prepared.find(id); it != prepared.end())
          for (const auto& [d, _] : it->second) digests.emplace_back(d);
      }
      const Machine& live = machines.at(id);
      Json cell = nullptr;
      if (auto b = live.buses.find(live.notificationBus); b != live.buses.end())
        cell = static_cast<double>(b->second.first.offset);
      return ok(Json::Object{{"machine", live.name}, {"id", id}, {"notificationCell", cell},
                             {"live", kline::sha256_hex(kline::jcs(live.declared))}, {"prepared", digests}});
    });
    server.route("POST", "/api/machines/:id/swap", [this](const http::Request& req) {
      auto body = parse_body(req);
      const std::string digest = body.at("digest").as_string();
      if (digest.empty()) return http::error_response("body needs a digest", 400);
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const std::string id = resolve_machine_id(req.pathParams.at("id"));
      if (id.empty()) return http::error_response("Machine not found", 404);
      Machine next;
      {
        std::lock_guard<std::mutex> lock(preparedMutex);
        auto it = prepared.find(id);
        auto pit = it == prepared.end() ? decltype(it->second.begin())() : it->second.begin();
        bool found = false;
        if (it != prepared.end())
          for (pit = it->second.begin(); pit != it->second.end(); ++pit)
            if (pit->first == digest) { found = true; break; }
        if (!found) return http::error_response("no prepared form " + digest, 409);
        next = std::move(pit->second);
        it->second.erase(pit);
        if (it->second.empty()) prepared.erase(it);
      }
      const Machine* live = spaceRuntime.running_machine(id);
      if (!live) return http::error_response("Machine not running", 409);
      const std::string from = kline::sha256_hex(kline::jcs(live->declared));
      // Synchronize with the current internment: each event takes its activity
      // from the live machine, matched by sequence and event id; a sequence or
      // event the live form did not have starts at rest.
      std::set<std::string> changed, removed;
      std::map<std::string, std::string> liveForms;
      for (const auto& sj : live->declared.at("sequences").is_array() ? live->declared.at("sequences").array() : Json::Array{})
        liveForms[sj.at("id").as_string()] = kline::jcs(sj);
      std::set<std::string> nextIds;
      for (const auto& sj : next.declared.at("sequences").is_array() ? next.declared.at("sequences").array() : Json::Array{}) {
        const std::string sid = sj.at("id").as_string();
        nextIds.insert(sid);
        auto lf = liveForms.find(sid);
        if (lf != liveForms.end() && lf->second != kline::jcs(sj)) changed.insert(sid);
      }
      for (const auto& [sid, _] : liveForms) if (!nextIds.count(sid)) { changed.insert(sid); removed.insert(sid); }
      const auto& liveSeqs = live->sequence_map();
      for (auto& [sid, seq] : next.sequences_for_restore()) {
        auto ls = liveSeqs.find(sid);
        if (ls == liveSeqs.end()) { seq.reset(); continue; }
        const auto& liveEvents = ls->second.event_map();
        for (auto& [eid, ev] : seq.events_for_restore()) {
          auto le = liveEvents.find(eid);
          if (le == liveEvents.end()) {
            ev.isInitial ? ev.set_active() : ev.clear_active();
            ev.clear_was_just_matched();
            continue;
          }
          if (le->second.is_active()) {
            auto chain = le->second.provenance_chain();
            if (!chain.empty()) chain.pop_back();
            ev.set_active(chain);
          } else {
            ev.clear_active();
          }
          le->second.was_just_matched() ? ev.set_was_just_matched() : ev.clear_was_just_matched();
        }
      }
      next.sourceFile = live->sourceFile;
      next.outputMergeLocked = live->outputMergeLocked;
      if (klines && klines->controls().capture) {
        try { klines->on_machine_redeployed(live->name, changed, removed); }
        catch (const std::exception& e) { kline_failed(e); }
      }
      const std::string name = next.name;
      const std::string to = kline::sha256_hex(kline::jcs(next.declared));
      Machine registryCopy = next;
      registryCopy.transitionsInhibited = true;
      spaceRuntime.replace_machine(next);  // the pointer swap: one assignment under the step's lock
      machines[id] = std::move(registryCopy);
      pendingRedeployed.push_back(Json::Object{{"machine", name}, {"from", from}, {"to", to}});
      return ok(Json::Object{{"success", true}, {"machine", name}, {"from", from}, {"to", to}});
    });
    server.route("DELETE", "/api/machines/:id", [this](const http::Request& req) {
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      if (cloneSpace.is_clone(req.pathParams.at("id"))) return clone_refused();
      bool removed = remove_machine(req.pathParams.at("id"));
      return ok(Json::Object{{"success", removed}});
    });
    // The four routes below drive the RUNTIME's machine, not the machine
    // registry's, for the reason recorded on POST /api/engine/process: the
    // machine registry's copies carry transitionsInhibited, so process_input on
    // one returns the shape of a machine that matched nothing — 200,
    // `sequenceResults: {}`,
    // `totalInputs: 0`. Measured on a live three-runtime universe, every C++
    // machine answered that way while LSP and Scala returned three sequence
    // results for the same call. #254 fixed the engine-wide route and left
    // these five behind, and SURFACE_SPEC marks all of them implemented on all
    // three runtimes — presence without behaviour.
    //
    // The machine registry fallback is for a machine the runtime does not hold,
    // whose machine registry copy is the only one and is no longer inhibited
    // (add_machine).
    server.route("POST", "/api/machines/:id/process", [this](const http::Request& req) {
      const auto id = req.pathParams.at("id");
      const Vector input = json::to_numbers(parse_body(req).at("inputEvent"));
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(id);
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      if (auto result = spaceRuntime.process_machine(id, input)) return ok(to_json(*result));
      return ok(to_json(it->second.process_input(input)));
    });
    server.route("POST", "/api/machines/:id/process-universal", [this](const http::Request& req) {
      const auto id = req.pathParams.at("id");
      const Vector universal = json::to_numbers(parse_body(req).at("universalInputSpace"));
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(id);
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      // Resolved against the mapping of the machine that will be driven, so the
      // slice and the transition cannot be taken from two different copies.
      const Machine* running = spaceRuntime.running_machine(id);
      PerceptionMapper resolver(std::max(spaceRuntime.dimension(), static_cast<int>(universal.size())));
      const Vector resolved = resolver.resolve_input_event_vector_for_machine(
          universal, running ? *running : it->second);
      if (auto result = spaceRuntime.process_machine(id, resolved)) return ok(to_json(*result));
      return ok(to_json(it->second.process_input(resolved)));
    });
    server.route("POST", "/api/machines/process-universal/all", [this](const http::Request& req) {
      auto body = parse_body(req);
      auto universal = json::to_numbers(body.at("universalInputSpace"));
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      // Resolve against the grown perceptual space width rather than the launch
      // seed so short vectors read 0 past their end instead of failing 500 (#205).
      PerceptionMapper resolver(std::max(spaceRuntime.dimension(), static_cast<int>(universal.size())));
      // Resolved against the runtime's machines — the set that runs — so a
      // machine present in the machine registry and absent from the runtime is
      // not handed a slice it can do nothing with. Those still answer, below,
      // from the machine registry, which for them is the only copy.
      auto resolved = resolver.resolve_inputs_for_machines(universal, spaceRuntime.running_machines());
      Json::Object results;
      for (auto& [id, input] : resolved) {
        if (auto result = spaceRuntime.process_machine(id, input)) results[id] = to_json(*result);
      }
      auto machineRegistryOnly = resolver.resolve_inputs_for_machines(universal, machines);
      for (auto& [id, input] : machineRegistryOnly) {
        if (results.find(id) == results.end()) results[id] = to_json(machines[id].process_input(input));
      }
      return ok(Json::Object{{"results", results}});
    });
    // What-if asks what WOULD happen, so it persists nothing — but it must ask
    // of the state the universe is actually in. Copying the machine registry's
    // copy asked it of the machine as declared at load, and that copy inherited
    // transitionsInhibited, so the answer was "nothing" regardless.
    server.route("POST", "/api/machines/:id/whatif", [this](const http::Request& req) {
      const auto id = req.pathParams.at("id");
      const Vector input = json::to_numbers(parse_body(req).at("inputEvent"));
      std::shared_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(id);
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      Machine fallback = it->second;
      registryLock.unlock();
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      if (auto result = spaceRuntime.whatif_machine(id, input)) return ok(to_json(*result));
      fallback.transitionsInhibited = false;
      return ok(to_json(fallback.process_input(input)));
    });
    server.route("POST", "/api/machines/:id/whatif-universal", [this](const http::Request& req) {
      const auto id = req.pathParams.at("id");
      const Vector universal = json::to_numbers(parse_body(req).at("universalInputSpace"));
      std::shared_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(id);
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      Machine fallback = it->second;
      registryLock.unlock();
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      PerceptionMapper resolver(dimension);
      const Machine* running = spaceRuntime.running_machine(id);
      const Vector input = resolver.resolve_input_event_vector_for_machine(
          universal, running ? *running : fallback);
      if (auto result = spaceRuntime.whatif_machine(id, input)) return ok(to_json(*result));
      fallback.transitionsInhibited = false;
      return ok(to_json(fallback.process_input(input)));
    });
    server.route("GET", "/api/machines/json/list", [this](const http::Request&) {
      Json::Array arr;
      namespace fs = std::filesystem;
      // Corpus semantics manifest (may be absent — fields are then omitted).
      Json::Object semanticsByKey;
      try {
        Json manifest = load_semantics_manifest();
        semanticsByKey = manifest.at("machines").object();
      } catch (...) {}
      if (fs::exists(machinesDirectory)) for (const auto& p : fs::recursive_directory_iterator(machinesDirectory)) if (p.path().extension() == ".json") {
        std::string relFile = fs::relative(p.path(), machinesDirectory).generic_string();
        // A catalog of files, never opened: filename, relFile and the semantics
        // fields only (SURFACE_SPEC "The corpus file catalog", RealityEngine_CI#677,
        // option C). name/description/version/metadata/sequenceCount were
        // placeholders here and real values on Scala, a 2-1 split on all five.
        Json::Object entry{{"filename", p.path().filename().string()}, {"relFile", relFile}};
        // Manifest keys are "<domain>/<stem>": domains/<d>/X.json -> d/X, else core/X.
        std::string key = relFile.rfind("domains/", 0) == 0 ? relFile.substr(8) : "core/" + relFile;
        if (key.size() > 5 && key.ends_with(".json")) key.erase(key.size() - 5);
        auto found = semanticsByKey.find(key);
        if (found != semanticsByKey.end()) {
          entry["semanticsIri"] = found->second.at("iri").as_string();
          entry["semanticsHash"] = found->second.at("sha256").as_string();
        }
        arr.push_back(entry);
      }
      return ok(Json::Object{{"machines", arr}});
    });
    // Semantic audit trail (SEMANTIC_AUDIT_CONTRACT.md, milestone M5):
    // re:SequenceObservation records emitted while machines process input,
    // IRI-enriched from the corpus semantics manifest at read time.
    server.route("GET", "/api/audit/semantics", [this](const http::Request& req) {
      size_t limit = 100;
      auto limitQuery = req.queryParams.find("limit");
      if (limitQuery != req.queryParams.end()) {
        try { limit = static_cast<size_t>(std::max(0, std::stoi(limitQuery->second))); } catch (...) {}
      }
      // machine name -> ABox base IRI (manifest iri minus the #machine fragment).
      std::map<std::string, std::string> baseByName;
      try {
        Json manifest = load_semantics_manifest();
        for (const auto& [key, entry] : manifest.at("machines").object()) {
          (void)key;
          std::string iri = entry.at("iri").as_string();
          const auto hash = iri.find('#');
          if (hash != std::string::npos) baseByName[entry.at("name").as_string()] = iri.substr(0, hash);
        }
      } catch (...) {}

      std::vector<SequenceObservation> observations;
      {
        std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
        observations = spaceRuntime.semantic_audit().recent(limit);
      }
      Json::Array records;
      for (const auto& o : observations) {
        auto found = baseByName.find(o.machineName);
        const bool haveBase = found != baseByName.end();
        auto iri = [&](const std::string& prefix, const std::string& local) -> Json {
          if (!haveBase) return nullptr;
          return found->second + "#" + prefix + "-" + sanitize_local_name(local);
        };
        Json::Object record{
          {"type", std::string("re:SequenceObservation")},
          {"at", static_cast<double>(o.at)},
          {"machineId", o.machineId},
          {"machineName", o.machineName},
          {"machineIri", haveBase ? Json(found->second + "#machine") : Json(nullptr)},
          {"sequenceId", o.sequenceId},
          {"sequenceIri", iri("seq", o.sequenceId)},
          {"stepId", o.stepId},
          {"stepIri", iri("step", o.stepId)},
          {"completed", o.completed},
          {"determinationIri", o.determinationId.empty() ? Json(nullptr) : iri("out", o.determinationId)},
          {"actionCode", o.actionCode.empty() ? Json(nullptr) : Json(o.actionCode)},
          {"ragStatus", o.ragStatus.empty() ? Json(nullptr) : Json(o.ragStatus)}};
        records.push_back(record);
      }
      return ok(Json::Object{{"records", records}, {"count", static_cast<double>(records.size())}});
    });
    // OWL semantic identity (roadmap M4): IRI + ABox content hash from the
    // corpus semantics/abox-manifest.json, keyed by machine name. Contract
    // mirrors the Scala and TypeScript engines.
    server.route("GET", "/api/machines/semantics/:name", [this](const http::Request& req) {
      const std::string name = url_decode(req.pathParams.at("name"));
      Json manifest;
      try {
        manifest = load_semantics_manifest();
      } catch (const std::exception& e) {
        return http::error_response(std::string("semantics manifest unavailable: ") + e.what(), 404);
      }
      for (const auto& [key, entry] : manifest.at("machines").object()) {
        if (entry.at("name").as_string() != name) continue;
        return ok(Json::Object{
          {"name", name},
          {"machineKey", key},
          {"semanticsIri", entry.at("iri").as_string()},
          {"semanticsHash", entry.at("sha256").as_string()},
          {"sourceFile", entry.at("sourceFile").as_string()},
          {"ontology", manifest.at("ontology").as_string()}});
      }
      return http::error_response("No semantics manifest entry for machine: " + name, 404);
    });
    server.route("GET", "/api/machines/json/:name", [this](const http::Request& req) {
      std::string name = req.pathParams.at("name");
      if (name.find("..") != std::string::npos) return http::error_response("Invalid machine name: " + name, 400);
      std::string filename = name.ends_with(".json") ? name : name + ".json";
      // Flat path first, then recursive basename search — corpus files may
      // live in domain subdirectories (filenames are globally unique).
      std::filesystem::path path = find_machine_file(machinesDirectory, filename);
      std::ifstream in(path);
      if (!in) return http::error_response("Machine file not found: " + name, 404);
      std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      // Same id canonicalization as startup loading so re-loading a corpus
      // file replaces the startup machine instead of duplicating it.
      std::string stem = path.stem().string();
      std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return std::isalnum(c) ? static_cast<char>(std::tolower(c)) : '-'; });
      Machine m;
      try {
        m = load_machine_from_json_string(raw, "machine-" + stem);
      } catch (const NotDisjoint& e) {
        return not_disjoint(e);
      }
      m.sourceFile = path.filename().string();
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      add_machine(m);
      // The full form, as GET /api/machines/:id serves it; with
      // machineJsonSummary on, the list form, as GET /api/machines lists it
      // (RealityEngine_CI#886).
      return ok(Json::Object{{"success", true}, {"machine", m.to_json(!machineJsonSummary)}, {"message", "Machine loaded successfully"}});
    });
    server.route("POST", "/api/machines/json/import", [this](const http::Request& req) {
      Machine m;
      try {
        m = load_machine_from_json_string(req.body);
      } catch (const NotDisjoint& e) {
        return not_disjoint(e);
      }
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      add_machine(m);
      return ok(Json::Object{{"success", true}, {"machine", m.to_json(true)}});
    });
    // The export is a CORPUS DOCUMENT, and must satisfy the corpus schema.
    //
    // It declares `version: "1.0.0"` in the `{version, machine}` envelope, which
    // is exactly `RealityEngine_Machines/schemas/machine.schema.json` — so the
    // payload claims to be a corpus file and ought to validate as one. It did
    // not, in two ways (RealityEngine_CI#436):
    //
    //   arbiterRule='passthrough'  against  enum: ["PASSTHROUGH"]
    //   inputSequences inside metadata, where the schema declares it at machine
    //   level
    //
    // Both come from exporting this engine's INTERNAL form: the arbiter rule is
    // normalised to lower case at parse, and inputSequences is stashed in
    // metadata at load. Scala converts back to the corpus form on export and its
    // payload validates; this one and LSP's do not.
    //
    // Scoped to the export rather than to Machine::to_json, which also serves
    // GET /api/machines. That listing is a runtime view, makes no claim to be a
    // corpus document, and consumers read its lower-case `arbiterRule` today.
    //
    // Exported as it is *running* (#37, and active_vectors_json): the runtime
    // state corpus_document carries through — isActive, state, wasJustMatched —
    // only moves on the spaceRuntime's copy. Reading the machine registry's
    // exported every machine as freshly loaded however far it had advanced,
    // which LSP and Scala do not (RealityEngine_CI#464). The registered copy
    // stays the answer for a machine the spaceRuntime does not hold.
    server.route("GET", "/api/machines/:id/export", [this](const http::Request& req) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const Machine* live = spaceRuntime.running_machine(it->first);
      return ok(Json::Object{{"version", "1.0.0"},
                             {"machine", corpus_document(live ? *live : it->second)}});
    });
    server.route("GET", "/api/machines/:id/checkpoints", [this](const http::Request& req) {
      Json::Array arr;
      std::lock_guard<std::mutex> lock(checkpointMutex);
      for (const auto& [cpId, cp] : checkpoints[req.pathParams.at("id")]) {
        arr.push_back(Json::Object{{"id", cpId}, {"label", cp.label}, {"timestamp", static_cast<double>(cp.timestamp)}});
      }
      return ok(arr);
    });
    // The merge knob, readable always and settable only while unlocked.
    //
    // Declared on the machine (`outputMergeTransformation`, default "or") so it
    // is carried from the moment the machine is interned, and mutable here so a
    // run can be retuned between steps without reloading the corpus. It is a
    // training variable; both properties are needed.
    //
    // The interlock starts LOCKED. Retuning a training variable by accident
    // produces a run whose results mean nothing and which nothing distinguishes
    // from a valid one, so unlocking is a separate, deliberate act.
    //
    // Every write applies to the spaceRuntime's machine as well as the machine registry
    // copy: those are two objects and only the spaceRuntime's is stepped, so
    // setting one alone would leave the knob reading differently from the knob
    // in force.
    server.route("GET", "/api/machines/:id/output-merge", [this](const http::Request& req) {
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const Machine* live = spaceRuntime.running_machine(req.pathParams.at("id"));
      const Machine& m = live ? *live : it->second;
      Json::Array available;
      // Boolean gates first, then the multi-valued chain folds. Order is the
      // enum's, so this list and `output_merge_from_string` stay readable
      // against each other — a name here that the parser rejects is a 400 the
      // UI offered.
      for (const auto& name : {"or", "and", "xor", "nor", "nand",
                               "meet", "join", "strong-conjunction",
                               "strong-disjunction", "discrete-median"})
        available.push_back(std::string(name));
      return ok(Json::Object{
        {"machineId", m.id}, {"machineName", m.name},
        {"outputMergeTransformation", to_string(m.outputMergeTransformation)},
        {"locked", m.outputMergeLocked},
        {"available", available}});
    });
    server.route("PUT", "/api/machines/:id/output-merge", [this](const http::Request& req) {
      auto body = parse_body(req);
      if (!body.at("outputMergeTransformation").is_string())
        return http::error_response("outputMergeTransformation must be a string", 400);
      OutputMergeTransformation t;
      try { t = output_merge_from_string(body.at("outputMergeTransformation").as_string()); }
      catch (const std::exception& e) { return http::error_response(e.what(), 400); }
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      // 423 rather than 403: the refusal is about the resource's current state
      // and is cleared by unlocking, not about who is asking.
      if (it->second.outputMergeLocked)
        return http::error_response(
          "outputMergeTransformation is locked; unlock it before changing a training variable", 423);
      it->second.outputMergeTransformation = t;
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      spaceRuntime.set_output_merge_transformation(req.pathParams.at("id"), t);
      return ok(Json::Object{{"success", true}, {"machineId", it->second.id},
                             {"outputMergeTransformation", to_string(t)},
                             {"locked", it->second.outputMergeLocked}});
    });
    server.route("PUT", "/api/machines/:id/output-merge/lock", [this](const http::Request& req) {
      auto body = parse_body(req);
      if (!body.at("locked").is_bool())
        return http::error_response("locked must be a boolean", 400);
      const bool locked = body.at("locked").as_bool(true);
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      it->second.outputMergeLocked = locked;
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      spaceRuntime.set_output_merge_locked(req.pathParams.at("id"), locked);
      return ok(Json::Object{{"success", true}, {"machineId", it->second.id}, {"locked", locked}});
    });
    server.route("POST", "/api/machines/:id/checkpoints", [this](const http::Request& req) {
      auto body = parse_body(req);
      std::shared_lock<std::shared_mutex> registryLock(registryMutex);
      auto it = machines.find(req.pathParams.at("id"));
      if (it == machines.end()) return http::error_response("Machine not found", 404);
      // Snapshot the machine as it is *running*, not as it was loaded. The
      // machine registry copy is never stepped — the spaceRuntime holds the one that is —
      // so checkpointing it captured the machine's initial Reality Event
      // activation whatever state it had reached, and restoring it could not
      // return the machine to the step it was captured at (#37).
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      const Machine* live = spaceRuntime.running_machine(req.pathParams.at("id"));
      Checkpoint cp{make_id("checkpoint"), body.at("label").as_string(), now_ms(),
                    live ? *live : it->second};
      {
        std::lock_guard<std::mutex> lock(checkpointMutex);
        checkpoints[it->first][cp.id] = cp;
      }
      return ok(Json::Object{{"success", true}, {"checkpointId", cp.id}});
    });
    server.route("POST", "/api/machines/:machineId/checkpoints/:cpId/restore", [this](const http::Request& req) {
      std::unique_lock<std::shared_mutex> registryLock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      std::lock_guard<std::mutex> cpLock(checkpointMutex);
      auto machineIt = checkpoints.find(req.pathParams.at("machineId"));
      if (machineIt == checkpoints.end() || !machineIt->second.count(req.pathParams.at("cpId"))) return http::error_response("Checkpoint not found", 404);
      remove_machine(req.pathParams.at("machineId"));
      add_machine(machineIt->second.at(req.pathParams.at("cpId")).machine);
      return ok(Json::Object{{"success", true}});
    });
    server.route("DELETE", "/api/machines/:machineId/checkpoints/:cpId", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(checkpointMutex);
      bool removed = checkpoints[req.pathParams.at("machineId")].erase(req.pathParams.at("cpId")) > 0;
      return ok(Json::Object{{"success", removed}});
    });
    server.route("GET", "/api/machine-graph", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      return ok(spaceRuntime.machine_graph_data());
    });
    server.route("POST", "/api/perceptual-simulation/step", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      // A caller precondition, so 400 (SURFACE_SPEC.md, "Already-settled
      // instances", RealityEngine_CI#489). It surfaced as an uncaught throw: 500.
      if (!spaceRuntime.is_configured()) return http::error_response("Simulation not configured", 400);
      auto s = spaceRuntime.step();
      if (!s) return ok(Json::Object{{"done", true}, {"success", true}});
      Json stepJson = to_json(*s);
      stepJson.object()["clock"] = clock_json(lastCommit.lamport, lastCommit.commit, s->stepNumber);
      apply_step_facts(stepJson, step_facts(s->stepNumber));
      return ok(Json::Object{{"success", true}, {"step", stepJson}});
    });
    server.route("POST", "/api/perceptual-simulation/reset", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      spaceRuntime.reset();
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/perceptual-simulation/start", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      if (!spaceRuntime.is_configured()) return http::error_response("Simulation not configured", 400);
      spaceRuntime.start();
      start_autoplay();
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/perceptual-simulation/stop", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      spaceRuntime.stop();
      return ok(Json::Object{{"success", true}});
    });
    server.route("GET", "/api/perceptual-simulation/state", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      return ok(spaceRuntime.state_json());
    });
    // Arbitration records for the most recent step (ARBITER_CONTRACT.md 6).
    //
    // The records were produced and retained on the step all along; nothing
    // served them, so a resolution was indistinguishable from no resolution
    // from outside the process, and acceptance criteria 8 and 9 could not be
    // checked at all. A suppressed contribution in particular has to stay
    // attributable — "the agent's answer was discarded" is exactly the
    // operational fact the domain bus exists to surface.
    //
    // Wire shape matches the Scala runtime's /api/arbitration byte for byte;
    // cross-runtime parity is the acceptance test for this contract, so a
    // divergent shape here would defeat the endpoint's own purpose.
    //
    // Retention keyed by step (RealityEngine_CI#296): with arbitrationRetention
    // off this is the legacy object; on, it is the list of retained steps in
    // the window, oldest first, and `?step=N` addresses one of them.
    server.route("GET", "/api/arbitration", [this](const http::Request& req) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      auto stepIt = req.queryParams.find("step");
      if (stepIt != req.queryParams.end()) {
        const long n = parse_step(stepIt->second);
        if (n < 0) return http::error_response("step must be a non-negative integer", 400);
        if (!arbitrationRetention)
          return http::error_response(
              "arbitration retention is off; GET /api/arbitration?step=N needs arbitrationRetention true", 409);
        if (n > completedStep) return http::error_response("step " + std::to_string(n) + " has not resolved", 404);
        auto it = arbitrationSteps.find(n);
        if (it == arbitrationSteps.end())
          return http::error_response("step " + std::to_string(n) + " is no longer retained", 410);
        return ok(arbitration_step_json(n, it->second));
      }
      if (arbitrationRetention) {
        Json::Array steps;
        const long from = std::max(0L, completedStep - arbitrationWindow + 1);
        for (auto it = arbitrationSteps.lower_bound(from);
             it != arbitrationSteps.end() && it->first <= completedStep; ++it)
          steps.push_back(arbitration_step_json(it->first, it->second));
        return ok(Json{steps});
      }
      const Json::Array records = arbitration_records_json(spaceRuntime.last_arbitration(), false);
      const auto& registry = ArbitrationRegistry::instance();
      return ok(Json::Object{
          {"registryEntries", static_cast<double>(registry.size())},
          {"registrySource", registry.source().empty() ? Json{} : Json{registry.source()}},
          {"shards", static_cast<double>(arbiter_shards())},
          {"count", static_cast<double>(records.size())},
          {"records", records}});
    });
    // The instance's clock (#296): its UUID, the Lamport value of the newest
    // committed step (never reset), and that step's number (-1 before the
    // first since boot or reset).
    server.route("GET", "/api/engine/clock", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      Json out = clock_json(lastCommit.lamport, lastCommit.commit, completedStep);
      out.object()["headers"] = clock_headers_json(clock);
      return ok(out);
    });
    server.route("GET", "/api/perceptual-simulation/history", [this](const http::Request&) {
      Json::Array arr;
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      for (const auto& s : spaceRuntime.history()) arr.push_back(to_json(s));
      return ok(Json::Object{{"history", arr}});
    });
    server.route("POST", "/api/perceptual-simulation/configure/chunk", [this](const http::Request& req) {
      auto body = parse_body(req);
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      if (body.at("reset").as_bool(false)) buffer.clear();
      // The input sequence's Reality Events, under `events` (RealityEngine_CI#489).
      for (const auto& e : body.at("events").is_array() ? body.at("events").array() : Json::Array{}) buffer.push_back(json::to_numbers(e));
      const auto& cfg = body.at("config").is_object() ? body.at("config") : body;
      if (cfg.at("inputRegion").is_object()) {
        bufferedRegion = {static_cast<int>(cfg.at("inputRegion").at("offset").as_number()), static_cast<int>(cfg.at("inputRegion").at("length").as_number())};
        bufferedDelay = static_cast<long>(cfg.at("stepDelayMs").as_number(100));
        bufferedRegionSet = true;
        // maxSteps bounds the walk (RealityEngine_CI#489). This runtime read it
        // nowhere, so a bounded simulation ran to the end of its sequence here
        // and stopped early on LSP and Scala.
        bufferedMaxSteps = cfg.at("maxSteps").is_number()
            ? std::optional<int>(static_cast<int>(cfg.at("maxSteps").as_number()))
            : std::nullopt;
      }
      return ok(Json::Object{{"success", true}, {"bufferedEvents", static_cast<double>(buffer.size())}});
    });
    server.route("POST", "/api/perceptual-simulation/configure/commit", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
      // Without a region there is nowhere to write the sequence; configuring
      // anyway put it on cell 0 (RealityEngine_CI#489, as Scala already refused).
      if (!bufferedRegionSet) return http::error_response("No config buffered. Send a chunk with config first.", 400);
      spaceRuntime.configure(buffer, bufferedRegion, bufferedDelay, bufferedMaxSteps);
      buffer.clear();
      bufferedRegionSet = false;
      bufferedMaxSteps.reset();
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/perception/diagnostic", [this](const http::Request& req) {
      auto universal = json::to_numbers(parse_body(req).at("universalInputSpace"));
      std::shared_lock<std::shared_mutex> lock(registryMutex);
      std::lock_guard<std::mutex> spaceRuntimeLock(spaceRuntimeMutex);
      // Resolve against the grown perceptual space width so short vectors read
      // 0 past their end instead of throwing out_of_range (#205).
      PerceptionMapper resolver(std::max(spaceRuntime.dimension(), static_cast<int>(universal.size())));
      return ok(resolver.diagnostic_mapping(universal, machines));
    });
    server.route("GET", "/api/demo/multi-step", [this](const http::Request&) {
      return demo_machine_response("Multi-Step State Machine", "MultiStep.json", "Multi-Step State Machine");
    });
    server.route("GET", "/api/demo/data-center", [this](const http::Request&) {
      return demo_machine_response("Data Center Monitoring", "DataCenterMonitoring.json", "Data Center Monitoring");
    });
    server.route("GET", "/api/demo/kleene-star", [this](const http::Request&) {
      return demo_machine_response("Kleene Star Operator", "KleeneStar.json", "Kleene Star Operator");
    });
    server.route("POST", "/api/perceive", [this](const http::Request& req) {
      auto body = parse_body(req);
      // Only an explicit matchAlgorithmOverride overrides. `matchAlgorithm`
      // reports the algorithm in effect; it is not an instruction to replace
      // every element's declared comparatorType, and reading it as one made the
      // corpus's per-element matching semantics unreachable in normal operation
      // (RealityEngine_CI#201). Scala reads only the override and was the one
      // runtime matching the corpus as declared.
      std::optional<ComparatorType> overrideType;
      if (body.at("matchAlgorithmOverride").is_string()) overrideType = comparator_from_string(body.at("matchAlgorithmOverride").as_string());
      bool includeMachineResults = body.at("includeMachineResults").as_bool(body.at("compact").as_bool(false) ? false : includeMachineResultsDefault);
      bool includePerceptualSpace = body.at("includePerceptualSpace").as_bool(includePerceptualSpaceDefault);
      // Observation surface, like machineResults. Deliberately NOT folded into
      // `compact`, which omits exactly machineResults and nothing else —
      // widening it would silently change a wire several regression stages
      // already compare byte-for-byte (SURFACE_SPEC.md).
      bool includeActiveRegions = body.at("includeActiveRegions").as_bool(includeActiveRegionsDefault);

      // Polymorphic input — exactly one of vector / sparseVector / domainVectors.
      // The spaceRuntime's tolerant set_vector handles over/under-sized dense inputs.
      Vector assembled;
      bool haveInput = false;
      if (body.at("vector").is_array()) {
        assembled = json::to_numbers(body.at("vector"));
        haveInput = true;
      } else if (body.at("sparseVector").is_array()) {
        size_t maxIdx = 0;
        bool any = false;
        for (const auto& e : body.at("sparseVector").array()) {
          size_t idx = static_cast<size_t>(e.at("index").as_number());
          if (!any || idx > maxIdx) maxIdx = idx;
          any = true;
        }
        size_t len = std::max<size_t>(any ? maxIdx + 1 : 0, static_cast<size_t>(spaceRuntime.dimension()));
        assembled.assign(len, 0.0);
        for (const auto& e : body.at("sparseVector").array()) {
          assembled[static_cast<size_t>(e.at("index").as_number())] = e.at("value").as_number();
        }
        haveInput = true;
      } else if (body.at("domainVectors").is_array()) {
        size_t maxEnd = 0;
        for (const auto& r : body.at("domainVectors").array()) {
          size_t off = static_cast<size_t>(r.at("offset").as_number());
          size_t n = r.at("values").is_array() ? r.at("values").array().size() : 0;
          maxEnd = std::max(maxEnd, off + n);
        }
        size_t len = std::max<size_t>(maxEnd, static_cast<size_t>(spaceRuntime.dimension()));
        assembled.assign(len, 0.0);
        for (const auto& r : body.at("domainVectors").array()) {
          size_t off = static_cast<size_t>(r.at("offset").as_number());
          auto vals = json::to_numbers(r.at("values"));
          for (size_t i = 0; i < vals.size(); ++i) assembled[off + i] = vals[i];
        }
        haveInput = true;
      }
      if (!haveInput) return http::error_response("Provide exactly one of: vector, sparseVector, domainVectors", 400);

      SimulationStep step;
      InstanceClock::Stamp committedAt;
      StepFacts facts;
      {
        std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
        if(body.object().count("cloneGenerations")) {
          const auto& g=body.at("cloneGenerations");if(!g.is_object())return http::error_response("invalid clone generation snapshot",400);
          auto live=cloneSpace.live();if(g.object().size()!=live.size())return http::error_response("stale clone generation snapshot",409);
          for(const auto& c:live)if(!g.at(c.cloneId).is_number()||g.at(c.cloneId).as_number(-1)!=c.generation)return http::error_response("stale clone generation snapshot",409);
        }
        step = spaceRuntime.process_immediate(assembled, overrideType);
        committedAt = lastCommit;
        facts = step_facts(step.stepNumber);
        perception.perceptual_space().set_vector(step.perceptualSpace);
      }
      // Subset selector (RealityEngine_CI#367). Absent => the full step, on the
      // same wire as before. Present but matching nothing => an empty selection,
      // which is the honest answer; returning the universe instead would make
      // the filter unfalsifiable — a caller could never tell a working filter
      // from one that silently ignored them.
      StepSelector selector;
      if (body.at("only").is_object()) {
        selector.active = true;
        const Json& only = body.at("only");
        if (only.at("sequenceIds").is_array())
          for (const auto& v : only.at("sequenceIds").array())
            if (v.is_string()) selector.sequenceIds.insert(v.as_string());
        if (only.at("machineNames").is_array())
          for (const auto& v : only.at("machineNames").array())
            if (v.is_string()) selector.machineNames.insert(v.as_string());
      }
      Json out = to_json(step, includeMachineResults, includePerceptualSpace, includeActiveRegions,
                         selector);
      bool compact = body.at("compact").as_bool(false);
      auto compactQuery = req.queryParams.find("compact");
      if (compactQuery != req.queryParams.end()) compact = compactQuery->second == "true" || compactQuery->second == "1";
      if (compact) add_packed_merge_values(out);
      // The committed step's clock, so a PE can key what it records by the
      // RE's (instance, commit) (SURFACE_SPEC "Identity, clock and parity").
      out.object()["clock"] = clock_json(committedAt.lamport, committedAt.commit, step.stepNumber);
      apply_step_facts(out, facts);
      if (sseHub && sseHub->has_subscribers()) sseHub->broadcast(json::stringify(out));
      return ok(out);
    });
  }

private:
  // An empty body is an empty object. A body that is not JSON is bad input:
  // http::InvalidJsonBody, answered 400 by the server (CI#691, CPP#185).
  static Json parse_body(const http::Request& req) {
    if (req.body.empty()) return Json::Object{};
    try {
      return json::parse(req.body);
    } catch (const std::exception& e) {
      throw http::InvalidJsonBody{e.what()};
    }
  }

  // Restrict an ABox IRI local name to the generator's PN_LOCAL subset
  // (scripts/generate-owl.py sanitize()) so runtime IRIs match the corpus.
  static std::string sanitize_local_name(const std::string& local) {
    std::string out;
    out.reserve(local.size());
    for (char c : local) {
      const bool safe = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
      out += safe ? c : '_';
    }
    return out.empty() ? "unnamed" : out;
  }

  // Percent-decode a path parameter (machine names contain spaces).
  static std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) && std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
        out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
        i += 2;
      } else {
        out += s[i];
      }
    }
    return out;
  }
  static http::Response ok(const Json& value) { return http::json_response(json::stringify(value)); }
  // An error carrying fields beside its message: a clone refusal's `reason`, a
  // recycle's current `generation`.
  static http::Response refused(int status, const std::string& message, Json::Object extra) {
    extra["error"] = message;
    return http::json_response(json::stringify(Json(extra)), status);
  }
  // A clone changes only through recycle: PUT, PATCH or DELETE on one would
  // leave its block held by a machine that no longer exists.
  // SURFACE_SPEC "CESs are disjoint": nothing is interned.
  static http::Response not_disjoint(const NotDisjoint& e) {
    Json::Array events;
    for (const auto& x : e.events) events.emplace_back(x);
    http::Response r = ok(Json::Object{{"error", e.error}, {"machine", e.machine}, {"events", events}});
    r.status = 422;
    return r;
  }
  static http::Response clone_refused() {
    return http::error_response("a clone changes only through POST /api/engine/recycle/machine/:cloneId", 409);
  }
  // A whole number, optionally negative, and nothing else.
  static bool parse_whole(const std::string& s, long& out) {
    if (s.empty() || s.size() > 18) return false;
    size_t i = (s[0] == '-') ? 1 : 0;
    if (i == s.size()) return false;
    for (size_t j = i; j < s.size(); ++j) if (!std::isdigit(static_cast<unsigned char>(s[j]))) return false;
    out = std::stol(s);
    return true;
  }
  static Json string_array(const std::vector<std::string>& values) {
    Json::Array out;
    for (const auto& value : values) out.emplace_back(value);
    return out;
  }
  static double cosine(const Vector& a, const Vector& b) {
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) dot += a[i] * b[i];
    for (double v : a) na += v * v;
    for (double v : b) nb += v * v;
    if (na == 0.0 || nb == 0.0) return 0.0;
    return dot / (std::sqrt(na) * std::sqrt(nb));
  }
  static Vector searchable_vector_values(const Json& vector) {
    if (vector.at("vector").is_array()) return json::to_numbers(vector.at("vector"));
    Vector values;
    const Json& elements = vector.at("elements");
    if (!elements.is_array()) return values;
    for (const auto& element : elements.array()) {
      if (element.is_object()) values.push_back(element.at("value").as_number());
      else values.push_back(element.as_number());
    }
    return values;
  }
  static RealityEvent vector_from_json(const Json& body) {
    std::vector<VectorElement> elements;
    for (const auto& ej : body.at("elements").is_array() ? body.at("elements").array() : Json::Array{}) {
      VectorElement element;
      element.value = ej.at("value").as_number();
      element.dontCare = element.value == kDontCareSymbol;
      if (ej.at("comparatorType").is_string()) element.comparatorType = comparator_from_string(ej.at("comparatorType").as_string());
      if (ej.at("threshold").is_number()) element.threshold = ej.at("threshold").as_number();
      elements.push_back(element);
    }
    RealityEvent vector(elements, body.at("isInitial").as_bool(false), body.at("id").as_string(make_id("vector")));
    for (const auto& next : body.at("nextEventIds").is_array() ? body.at("nextEventIds").array() : Json::Array{}) vector.add_next_vector(next.as_string());
    for (const auto& output : body.at("outputEvents").is_array() ? body.at("outputEvents").array() : Json::Array{}) {
      std::map<std::string, Json> metadata;
      if (output.at("metadata").is_object()) metadata = output.at("metadata").object();
      vector.add_output_vector({output.at("id").as_string(make_id("output")), json::to_numbers(output.at("vector")), metadata, now_ms(), {}});
    }
    return vector;
  }
  static CriticalEventSequence sequence_from_json(const Json& body) {
    CriticalEventSequence seq(body.at("name").as_string("unnamed"), body.at("id").as_string(make_id("sequence")));
    if (body.at("metadata").is_object()) seq.metadata = body.at("metadata").object();
    for (const auto& vector : body.at("events").is_array() ? body.at("events").array() : Json::Array{}) seq.add_vector(vector_from_json(vector));
    return seq;
  }
  static std::string qdrant_url() {
    const char* value = std::getenv("QDRANT_URL");
    return value ? value : "http://localhost:4333";
  }
  static std::string collection_name() {
    const char* value = std::getenv("COLLECTION_NAME");
    return value ? value : "reality-events";
  }

  std::filesystem::path semantic_bus_registry_path() const {
    if (const char* explicitPath = std::getenv("SEMANTIC_BUS_REGISTRY")) {
      if (*explicitPath) return std::filesystem::path(explicitPath);
    }

    std::filesystem::path cursor = std::filesystem::absolute(machinesDirectory);
    for (int i = 0; i < 6 && !cursor.empty(); ++i) {
      std::filesystem::path candidate = cursor / "domains" / "semantic-bus-registry.json";
      if (std::filesystem::exists(candidate)) return candidate;
      cursor = cursor.parent_path();
    }
    return std::filesystem::absolute(machinesDirectory).parent_path() / "domains" / "semantic-bus-registry.json";
  }

  Json load_semantic_bus_registry() const {
    const auto path = semantic_bus_registry_path();
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    Json registry = json::parse(buffer.str());
    if (!registry.is_object() || !registry.at("semanticBuses").is_array()) {
      throw std::runtime_error("invalid registry shape at " + path.string());
    }
    return registry;
  }

  // OWL semantics manifest (RealityEngine_Machines semantics/abox-manifest.json):
  // per-machine semantic identity — ABox IRI + content hash — for the
  // cross-engine semantic-equivalence surface (roadmap milestone M4).
  std::filesystem::path semantics_manifest_path() const {
    if (const char* explicitPath = std::getenv("SEMANTICS_MANIFEST")) {
      if (*explicitPath) return std::filesystem::path(explicitPath);
    }
    std::filesystem::path cursor = std::filesystem::absolute(machinesDirectory);
    for (int i = 0; i < 6 && !cursor.empty(); ++i) {
      std::filesystem::path candidate = cursor / "semantics" / "abox-manifest.json";
      if (std::filesystem::exists(candidate)) return candidate;
      cursor = cursor.parent_path();
    }
    return std::filesystem::absolute(machinesDirectory).parent_path() / "semantics" / "abox-manifest.json";
  }

  Json load_semantics_manifest() const {
    const auto path = semantics_manifest_path();
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    Json manifest = json::parse(buffer.str());
    if (!manifest.is_object() || !manifest.at("machines").is_object()) {
      throw std::runtime_error("invalid semantics manifest shape at " + path.string());
    }
    return manifest;
  }

  int bits_per_element_for_machine(const std::string& machineId) const {
    std::shared_lock<std::shared_mutex> lock(registryMutex);
    auto it = machines.find(machineId);
    if (it == machines.end() || !it->second.perceptualMapping || !it->second.perceptualMapping->bitsPerElement) return 8;
    int bits = *it->second.perceptualMapping->bitsPerElement;
    return is_allowed_bits_per_element(bits) ? bits : 8;
  }

  Json storage_footprint_json() const {
    Json::Array perMachine;
    Json::Object widthHistogram{{"1", 0.0}, {"2", 0.0}, {"4", 0.0}, {"8", 0.0}};
    size_t totalCells = 0;
    size_t totalFloat64Bytes = 0;
    size_t totalPackedBytes = 0;

    std::shared_lock<std::shared_mutex> lock(registryMutex);
    for (const auto& [id, machine] : machines) {
      if (!machine.perceptualMapping) continue;
      int bits = machine.perceptualMapping->bitsPerElement.value_or(8);
      if (!is_allowed_bits_per_element(bits)) bits = 8;
      const size_t cells = static_cast<size_t>(machine.perceptualMapping->input.length + machine.perceptualMapping->output.length);
      auto footprint = storage_footprint(cells, bits);
      totalCells += cells;
      totalFloat64Bytes += footprint.float64Bytes;
      totalPackedBytes += footprint.packedBytes;
      widthHistogram[std::to_string(bits)] = widthHistogram[std::to_string(bits)].as_number() + 1.0;
      perMachine.push_back(Json::Object{
        {"machineId", id},
        {"machineName", machine.name},
        {"bitsPerElement", static_cast<double>(bits)},
        {"inputCells", static_cast<double>(machine.perceptualMapping->input.length)},
        {"outputCells", static_cast<double>(machine.perceptualMapping->output.length)},
        {"float64Bytes", static_cast<double>(footprint.float64Bytes)},
        {"packedBytes", static_cast<double>(footprint.packedBytes)},
        {"shrinkFactor", footprint.shrinkFactor}
      });
    }

    double shrink = totalPackedBytes == 0 ? 0.0 : static_cast<double>(totalFloat64Bytes) / static_cast<double>(totalPackedBytes);
    return Json::Object{
      {"machinesRegistered", static_cast<double>(machines.size())},
      {"totalCells", static_cast<double>(totalCells)},
      {"totalFloat64Bytes", static_cast<double>(totalFloat64Bytes)},
      {"totalPackedBytes", static_cast<double>(totalPackedBytes)},
      {"cumulativeShrinkFactor", shrink},
      {"widthHistogram", widthHistogram},
      {"perMachine", perMachine}
    };
  }

  void add_packed_merge_values(Json& step) const {
    Json& mergeBatch = step.object()["mergeBatch"];
    if (!mergeBatch.is_array()) return;
    for (auto& operation : mergeBatch.array()) {
      if (!operation.is_object()) continue;
      // A hold entry carries -1, which no packing encodes (1.6.3).
      if (operation.at("hold").as_bool()) continue;
      const int bits = bits_per_element_for_machine(operation.at("machineId").as_string());
      const Vector values = json::to_numbers(operation.at("values"));
      Json::Object packed{
        {"bitsPerElement", static_cast<double>(bits)},
        {"length", static_cast<double>(values.size())}
      };
      try {
        packed["base64"] = encode_packed_base64(values, bits);
      } catch (const std::exception& e) {
        packed["error"] = e.what();
      }
      operation.object()["valuesPacked"] = packed;
    }
  }

  // Resolve a name conflict by versioning the REQUESTED name and reallocating
  // its regions (SURFACE_SPEC, "POST /api/machines always ingests"; #357).
  //
  // The resident machine is never touched. The ingested one takes the lowest
  // unused ` v<n>`, n >= 2, and a fresh input and output region appended at the
  // end of the current perceptual space — input first, then output,
  // contiguously.
  //
  // The allocation is fixed rather than free because regions are NOT
  // engine-scoped the way ids are: mergeBatch carries region.offset,
  // activeRegions is ordered on it, and the merge batch is ordered by
  // (machineName, region.offset). An allocator choosing differently per runtime
  // would place every conflicted machine's output somewhere different on each
  // engine, and every comparison over those fields would report an allocation
  // difference as an engine divergence.
  //
  // Caller holds registryMutex and spaceRuntimeMutex.
  // The id a POST body declares for its machine, from either accepted shape
  // (the corpus envelope or the bare Machine object), or "" when it declares
  // none. The body has already parsed once, so this does not throw on it.
  static std::string declared_machine_id(const std::string& raw) {
    try {
      Json root = json::parse(raw);
      const Json& mj = root.at("machine").is_object() ? root.at("machine") : root;
      return mj.at("id").is_string() ? mj.at("id").as_string() : std::string();
    } catch (const std::exception&) {
      return std::string();
    }
  }

  bool version_on_conflict(Machine& m) {
    bool resident = false;
    for (const auto& [_, existing] : machines) {
      if (existing.name == m.name) { resident = true; break; }
    }
    if (!resident) return false;

    // The requested name's BASE — its trailing " v<n>" removed, if it has one.
    //
    // Appending to the requested name verbatim would give "Foo v2 v2" and then
    // "Foo v2 v2 v2", so a caller re-posting what it received would drift
    // further from the base on every attempt. Recovering the base keeps one
    // version sequence per machine name however the caller addresses it.
    std::string baseName = m.name;
    {
      const auto marker = baseName.rfind(" v");
      if (marker != std::string::npos && marker + 2 < baseName.size()) {
        const std::string digits = baseName.substr(marker + 2);
        if (digits.find_first_not_of("0123456789") == std::string::npos)
          baseName = baseName.substr(0, marker);
      }
    }
    for (int n = 2; ; ++n) {
      const std::string candidate = baseName + " v" + std::to_string(n);
      bool taken = false;
      for (const auto& [_, existing] : machines) {
        if (existing.name == candidate) { taken = true; break; }
      }
      if (!taken) { m.name = candidate; break; }
    }

    // The declared mapping is DISCARDED. A machine with no mapping cannot be
    // given one here — it never enters the perceptual space at all — so it is
    // ingested under its versioned name and nothing is allocated.
    if (!m.perceptualMapping) return true;

    const int base = spaceRuntime.dimension();
    const int inLen  = m.perceptualMapping->input.length;
    const int outLen = m.perceptualMapping->output.length;
    m.perceptualMapping->input  = RegionMapping{base, inLen};
    m.perceptualMapping->output = RegionMapping{base + inLen, outLen};
    return true;
  }

  // A machine as a corpus document: this engine's internal form converted back
  // to the shape machine.schema.json declares (RealityEngine_CI#436).
  //
  // Two conversions, both undoing a normalisation applied at load:
  //   - `arbiterRule` upper-cased, because the schema's enum is ["PASSTHROUGH"]
  //     and `arbiter_from_string` lower-cases on the way in;
  //   - `inputSequences` lifted out of `metadata` to machine level, where the
  //     schema declares it. It is stored in metadata internally by all three
  //     runtimes; exporting it there exports the storage rather than the
  //     document.
  //
  // Everything else is carried through unchanged, including the runtime state
  // the schema does not declare — `isActive`, `state`, `wasJustMatched` — which
  // `additionalProperties: true` permits and the Manager's live layer reads.
  Json corpus_document(const Machine& m) const {
    Json doc = m.to_json(true);
    auto& obj = doc.object();

    std::string rule = to_string(m.arbiter_rule());
    for (auto& c : rule) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    obj["arbiterRule"] = rule;

    auto metaIt = obj.find("metadata");
    if (metaIt != obj.end() && metaIt->second.is_object()) {
      auto& meta = metaIt->second.object();
      auto seqIt = meta.find("inputSequences");
      if (seqIt != meta.end()) {
        obj["inputSequences"] = seqIt->second;
        meta.erase(seqIt);
      }
    }
    return doc;
  }

  // ── Each machine's notification edge and clearer, added at load (SURFACE_SPEC
  // "Re-deployment"; owner, 2026-12-04; RealityEngine_CI#972) ──────────────
  // The cell is the machine's in <machinesDir>/../domains/mutation-bus-
  // allocation.json; one the allocation does not name takes the band's lowest
  // free cell. Nothing is added to the declared form.
  std::map<std::string, int> notificationCells;  // by machine name: the allocation, then runtime additions
  std::set<int> notificationUsed;
  int notificationBandOffset = -1;
  int notificationBandLength = 0;

  void load_notification_allocation(const std::string& machinesDir) {
    namespace fs = std::filesystem;
    const fs::path file = fs::path(machinesDir) / ".." / "domains" / "mutation-bus-allocation.json";
    try {
      std::ifstream in(file);
      if (!in) return;
      std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      Json alloc = json::parse(raw);
      notificationBandOffset = static_cast<int>(alloc.at("band").at("offset").as_number(-1));
      notificationBandLength = static_cast<int>(alloc.at("band").at("length").as_number(0));
      if (alloc.at("cells").is_object())
        for (const auto& [name, cell] : alloc.at("cells").object()) {
          notificationCells[name] = static_cast<int>(cell.as_number());
          notificationUsed.insert(static_cast<int>(cell.as_number()));
        }
      std::cerr << "Reality Engine notification cells — " << notificationCells.size() << " allocated in ["
                << notificationBandOffset << ":" << notificationBandOffset + notificationBandLength - 1 << "]\n";
    } catch (const std::exception& e) {
      notificationBandOffset = -1;
      std::cerr << "Reality Engine notification cells — allocation unreadable, none added: " << e.what() << "\n";
    }
  }

  void add_notification(Machine& m) {
    if (notificationBandOffset < 0 || m.cloneOf || !m.notificationBus.empty()) return;
    int cell = -1;
    if (auto it = notificationCells.find(m.name); it != notificationCells.end()) {
      cell = it->second;
    } else {
      for (int c = notificationBandOffset; c < notificationBandOffset + notificationBandLength; ++c)
        if (!notificationUsed.count(c)) { cell = c; break; }
      if (cell < 0) return;  // the band is full
      notificationCells[m.name] = cell;
      notificationUsed.insert(cell);
    }
    const std::string busId = "mutation/" + m.name;
    const RegionMapping region{cell, 1};
    m.buses[busId] = {region, region};
    m.notificationBus = busId;
    const Json regionJson = Json::Object{{"offset", static_cast<double>(cell)}, {"length", 1.0}};
    Json::Array ics = m.metadata.count("interconnections") && m.metadata.at("interconnections").is_array()
                          ? m.metadata.at("interconnections").array() : Json::Array{};
    ics.push_back(Json::Object{{"id", busId}, {"type", "mutation-bus"}, {"role", "notification"},
                               {"busInputRegion", regionJson}, {"busOutputRegion", regionJson}, {"synthesized", true}});
    m.metadata["interconnections"] = ics;
    CriticalEventSequence clearer("R = a -> !a", "mutation-notify-clear");
    clearer.bus = busId;
    clearer.metadata["synthesized"] = true;
    RealityEvent a(std::vector<VectorElement>{VectorElement{1.0, std::nullopt, 0.5}}, true, "mutation-notify-a");
    a.matchAlgorithm = m.matchAlgorithm;
    a.add_output_vector({"mutation-notify-not-a", Vector{0.0}, {}, now_ms(), {}});
    clearer.add_vector(a);
    m.add_sequence(clearer);
  }

  void add_machine(const Machine& declaredMachine) {
    Machine m = declaredMachine;
    add_notification(m);
    machines[m.id] = m;
    // The machine registry holds the machine as declared; the runtime holds the one
    // that runs. Where both exist only the runtime's may transition — without
    // that, any endpoint calling process_input on a machine registry copy advances a
    // copy nothing else observes and forks the two silently for the life of the
    // process.
    //
    // Where the runtime holds no copy, there is nothing to fork from. A machine
    // with no perceptualMapping cannot enter the perceptual space, so the
    // machine registry's is the only copy in existence; inhibiting it protects no
    // invariant and only makes the machine permanently unable to answer. This
    // used to be set unconditionally, which is the half of #254 that the
    // engine-wide fix did not reach.
    bool running = false;
    if (m.perceptualMapping) {
      try { spaceRuntime.add_machine(m); running = true; } catch (...) {}
    }
    machines[m.id].transitionsInhibited = running;
  }
  bool remove_machine(const std::string& id) {
    if (klines && klines->controls().capture) {
      if (const Machine* running = spaceRuntime.running_machine(id)) {
        try { klines->on_machine_removed(running->name); }
        catch (const std::exception& e) { kline_failed(e); }
      }
    }
    spaceRuntime.remove_machine(id);
    return machines.erase(id) > 0;
  }
  Json stats() const {
    int vectors = 0;
    for (const auto& [_, m] : machines) vectors += m.total_vector_count();
    return Json::Object{{"totalMachines", static_cast<double>(machines.size())}, {"totalEvents", static_cast<double>(vectors)}, {"domainWorkerPool", worker_pool_metrics_json()}};
  }
  Json active_vectors_json() const {
    Json::Array active;
    for (const auto& [id, registered] : machines) {
      // Read the machine as it is *running*, not as it was registered.
      //
      // add_machine keeps two copies — one in this machine registry, one in the
      // spaceRuntime — and only the spaceRuntime's is stepped. Reading the machine
      // registry here reported every Reality Event with its post-ingestion
      // isActive no matter how far the machine had advanced: the list was correct
      // at step 0
      // and then frozen for the life of the process. Matching still worked, so
      // mergeBatch, stepNumber and globalStep all agreed with LSP and Scala
      // while GET /api/engine/active stood still at the 27 initial events.
      //
      // This is #37 again, on a second endpoint. That issue added
      // running_machine() for exactly this reason — "the machine as it is
      // running, Reality Event activation included" — and fixed the
      // machine-detail path; this one was left on the machine registry and reproduced
      // the defect verbatim.
      //
      // Falls back to the registered copy when the spaceRuntime holds no such
      // machine. A machine without a perceptualMapping is never added there, so
      // it has no running form to report and its declared initial state is the
      // only truthful answer.
      const Machine* src = spaceRuntime.running_machine(id);
      if (src == nullptr) src = &registered;
      // all_sequences() returns by value; bind it once rather than copying the
      // whole vector again per iteration.
      auto sequences = src->all_sequences();
      for (auto& seq : sequences) {
        for (const auto* vector : seq.active_vectors()) {
          active.push_back(Json::Object{
            {"machineId", id},
            {"sequenceId", seq.id},
            {"vector", active_vector_json(*vector)}
          });
        }
      }
    }
    return active;
  }
  Json active_vector_json(const RealityEvent& vector) const {
    Json full = vector.to_json();
    Json::Array outs;
    for (const auto& o : full.at("outputEvents").is_array() ? full.at("outputEvents").array() : Json::Array{}) {
      outs.push_back(Json::Object{
        {"id", o.at("id")},
        {"metadata", o.at("metadata")},
        {"vector", o.at("vector")}
      });
    }
    return Json::Object{
      {"elements", full.at("elements")},
      {"id", full.at("id")},
      {"isActive", full.at("isActive")},
      {"isInitial", full.at("isInitial")},
      {"matchAlgorithm", full.at("matchAlgorithm")},
      {"metadata", full.at("metadata")},
      {"nextEventIds", full.at("nextEventIds")},
      {"outputEvents", outs},
      {"state", full.at("state")},
      {"wasJustMatched", full.at("wasJustMatched")}
    };
  }
  void record_engine_history(const Json& item) {
    std::lock_guard<std::mutex> lock(historyMutex);
    engineHistory.insert(engineHistory.begin(), item);
    if (engineHistory.size() > 256) engineHistory.resize(256);
  }
  Json sampler_stats() const {
    return Json::Object{
      {"isRunning", samplerRunning},
      {"sampleCount", static_cast<double>(samplerSampleCount)},
      {"bufferSize", 0.0},
      {"strategy", samplerStrategy},
      {"intervalMs", static_cast<double>(samplerIntervalMs)}
    };
  }
  // The clock as every surface reports it: {instance, lamport, commit, step}
  // (#600). lamport and commit are the committed step's, never a later receive.
  Json clock_json(long long lamport, long long commit, long step) const {
    return Json::Object{{"instance", clock.instance()},
                        {"lamport", static_cast<double>(lamport)},
                        {"commit", static_cast<double>(commit)},
                        {"step", static_cast<double>(step)}};
  }

  // One retained step: its records, canonically ordered, under its clock.
  Json arbitration_step_json(long step, const RetainedArbitration& retained) const {
    const Json::Array records = arbitration_records_json(retained.records, true);
    const auto& registry = ArbitrationRegistry::instance();
    return Json::Object{
        {"clock", clock_json(retained.lamport, retained.commit, step)},
        {"registryEntries", static_cast<double>(registry.size())},
        {"registrySource", registry.source().empty() ? Json{} : Json{registry.source()}},
        {"shards", static_cast<double>(arbiter_shards())},
        {"count", static_cast<double>(records.size())},
        {"records", records}};
  }

  // ── K-lines (#603) ────────────────────────────────────────────────────
  // The store is the instance's: <INSTANCE_KLINE_DIR>/<uuid>/, the parent
  // defaulting to the clock directory's sibling. An instance whose UUID was
  // minted keeps its K-lines in memory only: its UUID will not come back.
  std::unique_ptr<kline::Tracker> make_kline_tracker() {
    namespace fs = std::filesystem;
    const char* allocated = std::getenv("INSTANCE_UUID");
    std::string uuid = allocated ? allocated : "";
    std::transform(uuid.begin(), uuid.end(), uuid.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    fs::path dir;
    if (!uuid.empty() && uuid == clock.instance()) {
      fs::path parent;
      if (const char* d = std::getenv("INSTANCE_KLINE_DIR"); d && *d) parent = d;
      else {
        fs::path clockDir;
        if (const char* c = std::getenv("INSTANCE_CLOCK_DIR"); c && *c) clockDir = c;
        else {
          const char* home = std::getenv("HOME");
          clockDir = fs::path(home && *home ? home : ".") / ".reality-engine" / "clock";
        }
        parent = clockDir.parent_path() / "klines";
      }
      dir = parent / uuid;
    }
    const char* on = std::getenv("RE_KLINE_CAPTURE");
    const bool capture = on && (std::string(on) == "1" || std::string(on) == "true");
    // The store opens whatever the control says, so the routes always answer
    // from it; only capture writes to it.
    auto tracker = std::make_unique<kline::Tracker>(clock.instance(), kline::Store(dir), [this] { return clock.send(); });
    if (capture) {
      std::cerr << "K-line capture on — store " << (dir.empty() ? std::string("in memory") : dir.string())
                << " (read on demand)\n";
      tracker->start_capture_on_demand();
    }
    return tracker;
  }

  void kline_failed(const std::exception& e) {
    // A store that cannot be written stops capture rather than the engine,
    // and says so; the steps themselves are unaffected.
    std::cerr << "K-line capture stopped: " << e.what() << "\n";
    klines->controls().capture = false;
  }

  // The fingerprint and longest path of the resident corpus, recomputed when
  // machines are added or removed.
  // A snapshot's controls, machine controls, overrides and arbitration, by
  // corpus machine name (SURFACE_SPEC "The snapshot body"). Callers hold both locks.
  void snapshot_state(snapshot::CaptureRequest& cr) {
    Json::Object controls, machineControls, overrides;
    std::map<std::string, std::string> nameOf;
    for (const auto& [id, m] : spaceRuntime.running_machines()) nameOf[id] = m.name;
    for (auto& c : engine_controls()) {
      Json read = c.read();
      if (c.scope == "engine") {
        controls[c.name] = read.at("value");
      } else if (read.at("value").is_object()) {
        for (const auto& [id, v] : read.at("value").object()) {
          auto n = nameOf.find(id);
          if (n == nameOf.end()) continue;
          Json& per = machineControls[n->second];
          if (!per.is_object()) per = Json::Object{};
          per.object()[c.name] = v;
        }
      }
    }
    for (const auto& [id, m] : machines) {
      if (!nameOf.count(id)) continue;
      overrides[m.name] = Json::Object{{"arbiterRule", to_string(m.arbiter_rule())},
                                       {"outputMergeTransformation", to_string(m.outputMergeTransformation)},
                                       {"outputMergeLocked", m.outputMergeLocked}};
    }
    cr.controls = controls;
    cr.machineControls = machineControls;
    cr.machineOverrides = overrides;
    cr.arbitration = nullptr;
    if (arbitrationRetention) {
      const long from = cr.from.value_or(cr.to.value_or(completedStep));
      const long to = cr.to.value_or(from);
      Json::Array steps;
      for (const auto& [step, retained] : arbitrationSteps)
        if (step >= from && step <= to) steps.push_back(arbitration_step_json(step, retained));
      cr.arbitration = steps;
    }
  }

  // Re-establish a snapshot (SURFACE_SPEC "Routes", restore): controls, machine
  // controls, overrides, then activeAfter; for a corpus scope also the history
  // and the step count. A restore is a reset for K-line capture: open K-lines
  // close interrupted/reset. It commits no step, so lamport does not tick.
  bool restore_snapshot(const Json& snap, std::string& error) {
    std::map<std::string, std::string> idOf;
    for (const auto& [id, m] : spaceRuntime.running_machines()) idOf[m.name] = id;
    for (auto& c : engine_controls()) {
      if (c.scope != "engine" || !snap.at("controls").is_object()) continue;
      const Json& v = snap.at("controls").at(c.name);
      if (v.is_null()) continue;
      int status = 200;
      if (!c.write(Json::Object{{"value", v}}, error, status)) return false;
    }
    if (snap.at("machineControls").is_object())
      for (const auto& [name, per] : snap.at("machineControls").object()) {
        auto id = idOf.find(name);
        if (id == idOf.end() || !per.at("transitionsInhibited").is_bool()) continue;
        spaceRuntime.set_transitions_inhibited(id->second, per.at("transitionsInhibited").as_bool());
      }
    if (snap.at("machineOverrides").is_object())
      for (const auto& [name, o] : snap.at("machineOverrides").object()) {
        auto id = idOf.find(name);
        if (id == idOf.end()) continue;
        auto reg = machines.find(id->second);
        if (o.at("outputMergeTransformation").is_string()) {
          OutputMergeTransformation t;
          try { t = output_merge_from_string(o.at("outputMergeTransformation").as_string()); }
          catch (const std::exception& e) { error = e.what(); return false; }
          if (reg != machines.end()) reg->second.outputMergeTransformation = t;
          spaceRuntime.set_output_merge_transformation(id->second, t);
        }
        if (o.at("outputMergeLocked").is_bool()) {
          if (reg != machines.end()) reg->second.outputMergeLocked = o.at("outputMergeLocked").as_bool();
          spaceRuntime.set_output_merge_locked(id->second, o.at("outputMergeLocked").as_bool());
        }
      }
    const Json& kl = snap.at("kline");
    std::set<std::string> scope;
    const bool corpus = kl.at("scope").is_string();
    if (corpus) for (const auto& [name, _] : idOf) scope.insert(name);
    else for (const auto& n : kl.at("scope").array()) scope.insert(n.as_string());
    std::map<std::string, std::vector<PerceptualSpaceRuntime::RestoreEntry>> byMachine;
    for (const auto& e : kl.at("activeAfter").array())
      byMachine[e.at("machine").as_string()].push_back(
          {e.at("sequence").as_string(), e.at("event").as_string(), e.at("justMatched").as_bool()});
    spaceRuntime.restore_active_lists(scope, byMachine);
    // The held output cells come back with the active lists (#1108).
    spaceRuntime.restore_held(scope, snapshot::parse_held(kl.at("heldAfter")));
    // Any restore is a retention boundary (#904): the next step starts from the
    // live list, and until it the restored snapshot is what a capture returns.
    snapshotRetention.restore(snapshot::actives(spaceRuntime.running_machines()), kl, snap.at("arbitration"));
    if (corpus) {
      auto entry = [](const Json& j) {
        TrajectoryEntry t;
        t.stepNumber = static_cast<int>(j.at("stepNumber").as_number());
        t.length = static_cast<int>(j.at("length").as_number());
        for (const auto& c : j.at("nonZero").array())
          t.nonZero.push_back({static_cast<int>(c.at("index").as_number()), c.at("value").as_number()});
        return t;
      };
      std::vector<TrajectoryEntry> isre, osre;
      for (const auto& p : kl.at("pairs").array()) { isre.push_back(entry(p.at("isre"))); osre.push_back(entry(p.at("osre"))); }
      const int to = static_cast<int>(kl.at("span").at("to").as_number());
      spaceRuntime.restore_history(std::move(isre), std::move(osre), to);
      arbitrationSteps.clear();
      completedStep = to;
    }
    if (klines && klines->controls().capture) {
      klines->on_reset();
      // A restore is a reset for capture; the paths it restored in flight
      // open `entry` K-lines (SURFACE_SPEC "Windows", openings).
      klines->set_baseline(spaceRuntime.running_machines(), spaceRuntime.held_snapshot());
    }
    return true;
  }

  void refresh_corpus_facts() {
    if (fingerprintVersion == spaceRuntime.mapping_version()) return;
    std::vector<std::pair<std::string, Json>> declared;
    int longest = 1;
    for (const auto& [_, m] : spaceRuntime.running_machines()) {
      declared.emplace_back(m.name, m.declared.is_object() ? m.declared : Json(Json::Object{{"name", m.name}}));
      for (const auto& [sid, seq] : m.sequence_map()) {
        const auto& events = seq.event_map();
        // Longest simple path from an initial event, self-loops ignored.
        std::function<int(const std::string&, std::set<std::string>&)> walk =
            [&](const std::string& id, std::set<std::string>& seen) {
              auto it = events.find(id);
              if (it == events.end()) return 0;
              int best = 0;
              seen.insert(id);
              for (const auto& n : it->second.next_vector_ids())
                if (!seen.count(n)) best = std::max(best, walk(n, seen));
              seen.erase(id);
              return best + 1;
            };
        for (const auto& [eid, ev] : events)
          if (ev.isInitial) { std::set<std::string> seen; longest = std::max(longest, walk(eid, seen)); }
      }
    }
    corpusFingerprint = kline::corpus_fingerprint(declared);
    klines->set_longest_path(longest);
    fingerprintVersion = spaceRuntime.mapping_version();
  }

  // What the step reports beside its clock (SURFACE_SPEC 1.3.0, #972): the
  // corpus it ran under, its K-line delta, what was re-deployed before it, and
  // on each merge entry the K-lines that asserted it. Taken under
  // spaceRuntimeMutex with the step, applied to the response after.
  struct StepFacts {
    std::string fingerprint;
    bool capture = false;
    kline::Tracker::StepDelta delta;
    Json::Array redeployed;
  };
  StepFacts step_facts(long step) const {
    StepFacts f;
    f.fingerprint = corpusFingerprint;
    if (redeployedStep == step) f.redeployed = redeployedAtStep;
    f.capture = klines && klines->controls().capture;
    if (f.capture && klines->last_delta().step == step) f.delta = klines->last_delta();
    return f;
  }
  static void apply_step_facts(Json& out, const StepFacts& f) {
    auto& o = out.object();
    o["corpus"] = Json::Object{{"algorithm", "sha256/resident-declared-v1"}, {"fingerprint", f.fingerprint}};
    o["klines"] = f.capture ? Json(Json::Object{{"opened", f.delta.opened},
                                                {"closed", f.delta.closed},
                                                {"sustainEnded", f.delta.sustainEnded}})
                            : Json(nullptr);
    o["redeployed"] = f.redeployed;
    Json& batch = o["mergeBatch"];
    if (!batch.is_array()) return;
    for (auto& op : batch.array()) {
      if (!op.is_object()) continue;
      std::set<std::string> ids;
      if (f.capture) {
        const std::string machine = op.at("machineName").as_string();
        if (op.at("sequenceIds").is_array())
          for (const auto& sid : op.at("sequenceIds").array()) {
            if (!sid.is_string()) continue;
            auto it = f.delta.asserted.find({machine, sid.as_string()});
            if (it != f.delta.asserted.end()) ids.insert(it->second);
          }
      }
      Json::Array arr;
      for (const auto& id : ids) arr.emplace_back(id);
      op.object()["klines"] = std::move(arr);
    }
  }

  void capture_klines(long step) {
    if (!klines || !klines->controls().capture) return;
    try {
      if (step < 0) { klines->on_reset(); return; }
      refresh_corpus_facts();
      kline::StepView view;
      view.step = step;
      view.commit = lastCommit.commit;
      view.simulation = spaceRuntime.committing_step();
      view.running = &spaceRuntime.running_machines();
      view.isre = spaceRuntime.last_isre();
      view.osre = spaceRuntime.last_osre();
      const auto held = spaceRuntime.held_snapshot();
      view.held = &held;
      view.fingerprint = corpusFingerprint;
      klines->on_step(view);
    } catch (const std::exception& e) {
      kline_failed(e);
    }
  }

  // Drop every retained step outside the window ending at `latest`.
  void prune_arbitration_steps(long latest) {
    arbitrationSteps.erase(arbitrationSteps.begin(),
                           arbitrationSteps.lower_bound(latest - arbitrationWindow + 1));
  }

  // The declared shape of a control (SURFACE_SPEC.md, "/api/engine/config").
  // `default` is the specification's value, restated here so a reader of the
  // response can see what the runtime is supposed to hold as well as what it
  // does hold.
  static Json control_json(const std::string& name, const std::string& scope,
                           Json value, Json declaredDefault) {
    return Json::Object{
      {"name", name},
      {"scope", scope},
      {"value", std::move(value)},
      {"default", std::move(declaredDefault)},
      {"mutable", true}
    };
  }

  Json transitions_inhibited_control() const {
    Json::Object value;
    for (const auto& [id, inhibited] : spaceRuntime.transitions_inhibited())
      value[id] = inhibited;
    return control_json("transitionsInhibited", "machine", value, false);
  }

  // Every control on the pathway, in one table.
  //
  // Phase 1 carried its single control as `if (name != "transitionsInhibited")`
  // in each of four handlers. A branch per control is how a runtime implements
  // four of five and answers 404 for the rest while reporting success on
  // everything it does support — and this surface exists to be compared, so a
  // control missing from one runtime is the defect, not a difference.
  //
  // `write` reports its own failure rather than returning void: a write that
  // lands nowhere and answers 200 is the shape this pathway removes.
  struct EngineControl {
    std::string name;
    std::string scope;
    std::function<Json()> read;
    std::function<bool(const Json& body, std::string& error, int& status)> write;
    std::function<void()> reset;
  };

  // Callers hold spaceRuntimeMutex; nothing in here re-locks it, because
  // std::mutex is not recursive and re-locking on this thread deadlocks the
  // request.
  std::vector<EngineControl> engine_controls() {
    std::vector<EngineControl> controls;

    // An engine-scoped boolean: read it, write `value`, reset to the declared
    // default. Written once rather than four times, so the four cannot drift
    // apart the way the runtimes they mirror did.
    auto boolean_control = [this](std::string name, bool* slot, bool declaredDefault) {
      return EngineControl{
        name, "engine",
        [this, name, slot, declaredDefault] {
          return control_json(name, "engine", *slot, declaredDefault);
        },
        [name, slot](const Json& body, std::string& error, int& status) {
          if (!body.at("value").is_bool()) {
            error = name + " requires a boolean `value`";
            status = 400;
            return false;
          }
          *slot = body.at("value").as_bool();
          return true;
        },
        [slot, declaredDefault] { *slot = declaredDefault; }
      };
    };

    // Retention off is the legacy escape (#296): the legacy response, and
    // nothing kept per step. Turning it off drops what was kept, so the escape
    // restores the memory profile as well as the shape; turning it on starts
    // with the next committed step.
    controls.push_back(EngineControl{
      "arbitrationRetention", "engine",
      [this] { return control_json("arbitrationRetention", "engine", arbitrationRetention, false); },
      [this](const Json& body, std::string& error, int& status) {
        if (!body.at("value").is_bool()) {
          error = "arbitrationRetention requires a boolean `value`";
          status = 400;
          return false;
        }
        arbitrationRetention = body.at("value").as_bool();
        if (!arbitrationRetention) arbitrationSteps.clear();
        return true;
      },
      [this] {
        arbitrationRetention = false;
        arbitrationSteps.clear();
      }
    });
    // Narrowing takes effect at once, so the next read answers for the new
    // window.
    controls.push_back(EngineControl{
      "arbitrationWindow", "engine",
      [this] {
        return control_json("arbitrationWindow", "engine", static_cast<double>(arbitrationWindow),
                            static_cast<double>(kArbitrationWindowDefault));
      },
      [this](const Json& body, std::string& error, int& status) {
        const Json& v = body.at("value");
        if (!v.is_number() || v.as_number() < 0 || v.as_number() > kArbitrationWindowMax ||
            v.as_number() != std::floor(v.as_number())) {
          error = "arbitrationWindow requires a whole-number `value` in [0, " +
                  std::to_string(kArbitrationWindowMax) + "]";
          status = 400;
          return false;
        }
        arbitrationWindow = static_cast<long>(v.as_number());
        prune_arbitration_steps(completedStep);
        return true;
      },
      [this] {
        arbitrationWindow = kArbitrationWindowDefault;
        prune_arbitration_steps(completedStep);
      }
    });
    // The bound on live clones of one template on this engine instance
    // (SURFACE_SPEC.md, "The clone space"). Lowering it below the live count
    // refuses new clones of that template until the count falls; it never
    // recycles one.
    controls.push_back(EngineControl{
      "clone.maxActive", "engine",
      [this] {
        return control_json("clone.maxActive", "engine", static_cast<double>(cloneMaxActive),
                            static_cast<double>(clones::kMaxActiveDefault));
      },
      [this](const Json& body, std::string& error, int& status) {
        const Json& v = body.at("value");
        if (!v.is_number() || v.as_number() < 0 || v.as_number() > clones::kBlocks ||
            v.as_number() != std::floor(v.as_number())) {
          error = "clone.maxActive requires a whole-number `value` in [0, " + std::to_string(clones::kBlocks) + "]";
          status = 400;
          return false;
        }
        cloneMaxActive = static_cast<long>(v.as_number());
        return true;
      },
      [this] { cloneMaxActive = clones::kMaxActiveDefault; }
    });
    controls.push_back(EngineControl{
      "historyLimit", "engine",
      [this] {
        return control_json("historyLimit", "engine",
                            static_cast<double>(spaceRuntime.history_limit()), 250.0);
      },
      [this](const Json& body, std::string& error, int& status) {
        // A negative or fractional limit is refused rather than cast into a
        // size_t, where -1 becomes 18 446 744 073 709 551 615 and the bound
        // stops bounding anything.
        const Json& v = body.at("value");
        if (!v.is_number() || v.as_number() < 0 ||
            v.as_number() != std::floor(v.as_number())) {
          error = "historyLimit requires a non-negative whole-number `value`";
          status = 400;
          return false;
        }
        spaceRuntime.set_history_limit(static_cast<size_t>(v.as_number()));
        return true;
      },
      [this] { spaceRuntime.set_history_limit(250); }
    });
    controls.push_back(boolean_control("includeActiveRegions", &includeActiveRegionsDefault, true));
    controls.push_back(boolean_control("includeMachineResults", &includeMachineResultsDefault, true));
    controls.push_back(boolean_control("includePerceptualSpace", &includePerceptualSpaceDefault, true));
    // K-lines (#603; SURFACE_SPEC "Controls"). Off stops capture and leaves the
    // store untouched; on starts afresh, closing what the checkpoint holds.
    controls.push_back(EngineControl{
      "klineCapture", "engine",
      [this] { return control_json("klineCapture", "engine", klines->controls().capture, false); },
      [this](const Json& body, std::string& error, int& status) {
        if (!body.at("value").is_bool()) {
          error = "klineCapture requires a boolean `value`";
          status = 400;
          return false;
        }
        const bool on = body.at("value").as_bool();
        if (on && !klines->controls().capture) {
          try {
            klines->start_capture();
            klines->set_baseline(spaceRuntime.running_machines(), spaceRuntime.held_snapshot());
          } catch (const std::exception& e) { kline_failed(e); }
        } else if (!on) {
          klines->controls().capture = false;
        }
        return true;
      },
      [this] { klines->controls().capture = false; }
    });
    auto whole_number_control = [this](std::string name, long long declaredDefault, long long max,
                                       std::function<long long()> get, std::function<void(long long)> set) {
      return EngineControl{
        name, "engine",
        [name, declaredDefault, get] {
          return control_json(name, "engine", static_cast<double>(get()), static_cast<double>(declaredDefault));
        },
        [name, max, set](const Json& body, std::string& error, int& status) {
          const Json& v = body.at("value");
          if (!v.is_number() || v.as_number() < 0 || v.as_number() > static_cast<double>(max) ||
              v.as_number() != std::floor(v.as_number())) {
            error = name + " requires a whole-number `value` in [0, " + std::to_string(max) + "]";
            status = 400;
            return false;
          }
          set(static_cast<long long>(v.as_number()));
          return true;
        },
        [declaredDefault, set] { set(declaredDefault); }
      };
    };
    controls.push_back(whole_number_control(
        "klineFeedbackHops", 3, 16, [this] { return static_cast<long long>(klines->controls().feedbackHops); },
        [this](long long v) { klines->controls().feedbackHops = static_cast<int>(v); }));
    {
      // klineMaxSpan: a whole number in [1, 65536], applied to K-lines that
      // open after it changes (SURFACE_SPEC "Windows", the span limit).
      EngineControl span = whole_number_control(
          "klineMaxSpan", 256, 65536, [this] { return static_cast<long long>(klines->controls().maxSpan); },
          [this](long long v) { klines->controls().maxSpan = static_cast<int>(v); });
      auto inner = span.write;
      span.write = [inner](const Json& body, std::string& error, int& status) {
        if (body.at("value").is_number() && body.at("value").as_number() < 1) {
          error = "klineMaxSpan requires a whole-number `value` in [1, 65536]";
          status = 400;
          return false;
        }
        return inner(body, error, status);
      };
      controls.push_back(std::move(span));
    }
    // Phase 2, flow windows: klineFlowCapture opens new flow K-lines, and
    // klineQuietSteps (in [1, 1024]) closes one; both apply to K-lines that
    // open after they change (SURFACE_SPEC "Flow windows").
    controls.push_back(EngineControl{
      "klineFlowCapture", "engine",
      [this] { return control_json("klineFlowCapture", "engine", klines->controls().flowCapture, false); },
      [this](const Json& body, std::string& error, int& status) {
        if (!body.at("value").is_bool()) {
          error = "klineFlowCapture requires a boolean `value`";
          status = 400;
          return false;
        }
        klines->controls().flowCapture = body.at("value").as_bool();
        return true;
      },
      [this] { klines->controls().flowCapture = false; }
    });
    {
      EngineControl quiet = whole_number_control(
          "klineQuietSteps", 3, 1024, [this] { return static_cast<long long>(klines->controls().quietSteps); },
          [this](long long v) { klines->controls().quietSteps = static_cast<int>(v); });
      auto inner = quiet.write;
      quiet.write = [inner](const Json& body, std::string& error, int& status) {
        if (body.at("value").is_number() && body.at("value").as_number() < 1) {
          error = "klineQuietSteps requires a whole-number `value` in [1, 1024]";
          status = 400;
          return false;
        }
        return inner(body, error, status);
      };
      controls.push_back(std::move(quiet));
    }
    controls.push_back(whole_number_control(
        "klineStoreMaxBytes", 2147483648LL, 9007199254740991LL, [this] { return klines->controls().storeMaxBytes; },
        [this](long long v) { klines->controls().storeMaxBytes = v; klines->refresh_budget(); }));
    controls.push_back(boolean_control("machineJsonSummary", &machineJsonSummary, false));
    controls.push_back(EngineControl{
      "phaseDetail", "engine",
      [this] { return control_json("phaseDetail", "engine", spaceRuntime.phase_detail(), false); },
      [this](const Json& body, std::string& error, int& status) {
        if (!body.at("value").is_bool()) {
          error = "phaseDetail requires a boolean `value`";
          status = 400;
          return false;
        }
        spaceRuntime.set_phase_detail(body.at("value").as_bool());
        return true;
      },
      [this] { spaceRuntime.set_phase_detail(false); }
    });
    controls.push_back(EngineControl{
      "transitionsInhibited", "machine",
      [this] { return transitions_inhibited_control(); },
      [this](const Json& body, std::string& error, int& status) {
        if (!body.at("value").is_bool()) {
          error = "transitionsInhibited requires a boolean `value`";
          status = 400;
          return false;
        }
        const bool value = body.at("value").as_bool();
        // Machine-scoped: a write names a machine, or omits it to set every
        // one. Naming a machine that does not exist is 404 rather than a
        // silent no-op.
        if (body.at("machine").is_string()) {
          const std::string id = body.at("machine").as_string();
          if (!spaceRuntime.set_transitions_inhibited(id, value)) {
            error = "Machine not found: " + id;
            status = 404;
            return false;
          }
        } else {
          spaceRuntime.set_transitions_inhibited_all(value);
        }
        return true;
      },
      [this] { spaceRuntime.set_transitions_inhibited_all(false); }
    });
    return controls;
  }

  // The flat view of the same state `/api/engine/config` enumerates. Two views,
  // one store — a runtime holding two copies that can disagree does not conform
  // (SURFACE_SPEC.md, "/api/runtime/options and /api/engine/config are one
  // state").
  //
  // `projectionControls` is gone. It was an object of prose describing
  // request-body fields, emitted here and by Scala with a different key set,
  // absent on LSP, and read by nothing in any repository. Documentation of a
  // request field belongs in SURFACE_SPEC, where there is one copy; carried in
  // a response it was three copies that had already drifted, and it made this
  // surface impossible to compare byte-for-byte.
  Json runtime_options() const {
    return Json::Object{
      {"historyLimit", static_cast<double>(spaceRuntime.history_limit())},
      {"includeActiveRegions", includeActiveRegionsDefault},
      {"includeMachineResults", includeMachineResultsDefault},
      {"includePerceptualSpace", includePerceptualSpaceDefault},
      {"phaseDetail", spaceRuntime.phase_detail()}
    };
  }

  http::Response demo_machine_response(const std::string& machineName, const std::string& fileName, const std::string& displayName) {
    std::shared_lock<std::shared_mutex> lock(registryMutex);
    const Machine* machine = nullptr;
    for (const auto& [_, candidate] : machines) {
      if (candidate.name == machineName) {
        machine = &candidate;
        break;
      }
    }
    if (!machine) {
      return http::json_response(json::stringify(Json::Object{
        {"error", displayName + " machine not found. Please ensure " + fileName + " is loaded."}
      }), 404);
    }

    Json::Array sequenceNames;
    for (const auto& seq : machine->all_sequences()) sequenceNames.emplace_back(seq.name);
    const Json& inputSequences = machine->metadata.count("inputSequences") ? machine->metadata.at("inputSequences") : Json(nullptr);
    int inputVectorCount = 0;
    if (inputSequences.is_array() && !inputSequences.array().empty()) {
      const Json& vectors = inputSequences.array().front().at("events");
      if (vectors.is_array()) inputVectorCount = static_cast<int>(vectors.array().size());
    }

    Json::Object metadata = machine->metadata;
    metadata["name"] = machine->name;
    metadata["description"] = machine->description;
    metadata["machineId"] = machine->id;
    metadata["totalSequences"] = static_cast<double>(machine->sequence_count());
    metadata["sequenceNames"] = sequenceNames;
    metadata["totalInputVectors"] = static_cast<double>(inputVectorCount);

    return ok(Json::Object{
      {"success", true},
      {"machine", machine->to_json(true)},
      {"metadata", metadata},
      {"sequencesLoaded", static_cast<double>(machine->sequence_count())},
      {"inputVectorsLoaded", static_cast<double>(inputVectorCount)}
    });
  }

  struct Checkpoint {
    std::string id;
    std::string label;
    long long timestamp = 0;
    Machine machine;
  };

  std::map<std::string, Machine> machines;
  // Live clones and block generations (SURFACE_SPEC.md, "Cloneable machines"),
  // guarded by registryMutex like the machines they register. A restart loses
  // them all, and every generation starts again at 0.
  clones::Space cloneSpace;
  // clone.maxActive, guarded by spaceRuntimeMutex like every other control.
  long cloneMaxActive = clones::kMaxActiveDefault;
  // The id this engine instance was launched as (INSTANCE_ID, e.g. cpp-1): the
  // middle segment of every clone id. Without it nothing can be cloned.
  const std::string engineInstance = [] {
    const char* v = std::getenv("INSTANCE_ID");
    return std::string(v ? v : "");
  }();
  std::map<std::string, Json> vectorStore;
  std::map<std::string, CriticalEventSequence> sequences;
  std::map<std::string, std::map<std::string, Checkpoint>> checkpoints;
  mutable std::shared_mutex registryMutex;
  mutable std::mutex spaceRuntimeMutex;
  // The step completion point (RealityEngine_CI#375): the newest step whose
  // (ISRE, OSRE) pair is committed, published on stepCommitted. Both are guarded
  // by spaceRuntimeMutex -- the lock every step runs under -- so a waiter that
  // sees completedStep >= n sees step n's pair in the histories too. Steps are
  // numbered from 0; -1 means none has completed.
  std::condition_variable stepCommitted;
  long completedStep = -1;
  // The instance's Lamport clock (RealityEngine_CI#296): {instance, lamport,
  // step}. Booted with the service, before the corpus loads, so an allocated
  // instance that cannot keep its clock -- or whose UUID another live process
  // holds -- fails at once rather than after the load. Ticked under
  // spaceRuntimeMutex, once per committed step; never reset.
  InstanceClock clock = InstanceClock::boot();
  // The clock of the newest committed step since boot (#600): what
  // GET /api/engine/clock and a step's reply report. Before the first, the
  // clock as booted.
  InstanceClock::Stamp lastCommit{clock.lamport(), clock.commit()};
  // The ACS vote's policy and key (SURFACE_SPEC 1.7.0, RealityEngine_CI#1175),
  // read once at boot; an instance without them answers a vote 503 with why.
  struct AcsVoterSlot {
    std::optional<acs::Voter> voter;
    std::string error;
  };
  static AcsVoterSlot boot_acs_voter(const std::string& uuid) {
    try {
      return {acs::voter_from_env(uuid), ""};
    } catch (const std::exception& e) {
      return {std::nullopt, e.what()};
    }
  }
  AcsVoterSlot acsVoter = boot_acs_voter(clock.instance());
  // K-lines (RealityEngine_CI#603): the episodes captured at each committed
  // step, in the instance's store. The controls klineCapture (default false
  // until the PE half lands), klineFeedbackHops and klineStoreMaxBytes are on
  // /api/engine/config; RE_KLINE_CAPTURE=1 sets capture's initial value.
  // Guarded by spaceRuntimeMutex.
  std::unique_ptr<kline::Tracker> klines;
  std::string corpusFingerprint;
  long fingerprintVersion = -1;
  // Re-deployment (#972): prepared forms by machine id, in arrival order, and
  // the swaps reported on the next committed step.
  std::mutex preparedMutex;
  std::map<std::string, std::vector<std::pair<std::string, Machine>>> prepared;
  Json::Array pendingRedeployed;
  Json::Array redeployedAtStep;
  long redeployedStep = -2;

  // A route's :id is a machine id or its corpus name (SURFACE_SPEC
  // "Re-deployment"). Caller holds registryMutex.
  std::string resolve_machine_id(const std::string& raw) const {
    // Path parameters arrive percent-encoded; a name usually has spaces.
    std::string key;
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '%' && i + 2 < raw.size() && std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
          std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
        key += static_cast<char>(std::stoi(raw.substr(i + 1, 2), nullptr, 16));
        i += 2;
      } else {
        key += raw[i];
      }
    }
    if (machines.count(key)) return key;
    for (const auto& [id, m] : machines) if (m.name == key) return id;
    return std::string();
  }
  // Arbitration retention keyed by step (#296). Off by default: GET
  // /api/arbitration answers in its legacy shape and nothing is kept per step.
  // On, each committed step's records are kept under its step number, stamped
  // with the Lamport value it committed at, for the arbitrationWindow steps
  // ending at the latest. A map keyed by step rather than a ring of the latest
  // n, so the window's anchor can later move (K-line histories). Guarded by
  // spaceRuntimeMutex.
  bool arbitrationRetention = false;
  long arbitrationWindow = kArbitrationWindowDefault;
  std::map<long, RetainedArbitration> arbitrationSteps;
  // Runtime snapshots (#287): what each retained step needs, and the store.
  snapshot::Retention snapshotRetention;
  snapshot::Store snapshots = snapshot::Store::from_environment();
  mutable std::mutex vectorMutex;
  mutable std::mutex sequenceMutex;
  mutable std::mutex checkpointMutex;
  mutable std::mutex historyMutex;
  // The launch SEED, not the width of the perceptual space. add_machine grows
  // the space past this during loading and never writes back here, so this
  // stops being the answer to "how wide is the space" the moment the first
  // machine mapped beyond it loads. Ask spaceRuntime.dimension() for that
  // (RealityEngine_CI#422). Kept because PerceptionMapper is constructed
  // from it and PUT /api/config/dimension sets it.
  int dimension = 768;
  double matchThreshold = 0.5;
  PerceptualSpaceRuntime spaceRuntime;
  // Sub-phase probes inside merge_build, off unless asked for. An env default so
  // a run can be started with detail on without a follow-up PATCH, which matters
  // when the thing being measured is the first step after boot.
  const bool phaseDetailEnv = [] {
    const char* v = std::getenv("RE_PHASE_DETAIL");
    return v && (std::string(v) == "1" || std::string(v) == "true");
  }();
  PerceptionMapper perception;
  std::string machinesDirectory;
  std::vector<Json> engineHistory;
  std::vector<Vector> buffer;
  RegionMapping bufferedRegion{0, 1};
  long bufferedDelay = 100;
  bool bufferedRegionSet = false;
  std::optional<int> bufferedMaxSteps;
  // Auto-play (RealityEngine_CI#489): `start` steps the committed sequence every
  // stepDelayMs while the run is live. Each start takes a new generation, so a
  // loop left from an earlier start exits instead of stepping alongside it; a
  // stop, reset or commit clears `running`, which every loop checks under the
  // lock before stepping.
  std::atomic<unsigned long> autoplayGeneration{0};

  // Caller holds spaceRuntimeMutex. The loop takes it per step and sleeps
  // outside it, so the routes stay responsive between steps. Detached: the
  // server lives for the life of the process.
  void start_autoplay() {
    const unsigned long generation = ++autoplayGeneration;
    std::thread([this, generation] {
      for (;;) {
        long delay = 0;
        {
          std::lock_guard<std::mutex> lock(spaceRuntimeMutex);
          if (generation != autoplayGeneration.load() || !spaceRuntime.is_running()) return;
          try {
            if (!spaceRuntime.step()) return;  // done: step() has stopped the run
          } catch (const std::exception& e) {
            std::cerr << "perceptual-simulation auto-play stopped: " << e.what() << std::endl;
            spaceRuntime.stop();
            return;
          }
          if (!spaceRuntime.is_running()) return;
          delay = spaceRuntime.step_delay_ms();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delay > 0 ? delay : 1));
      }
    }).detach();
  }
  bool includeMachineResultsDefault = true;
  bool includePerceptualSpaceDefault = true;
  // Defaults stay full so no existing caller changes shape and the parity
  // gates keep comparing identical key sets until a caller opts out.
  bool includeActiveRegionsDefault = true;
  // GET /api/machines/json/:name serves the list form instead of the full form
  // (RealityEngine_CI#886).
  bool machineJsonSummary = false;
  bool samplerRunning = false;
  long samplerIntervalMs = 0;
  long long samplerSampleCount = 0;
  std::string samplerStrategy = "MANUAL";
  std::shared_ptr<http::Server::SseHub> sseHub = std::make_shared<http::Server::SseHub>();
};

} // namespace

int main(int argc, char** argv) {
  // Before any thread starts: bound glibc's per-thread arenas (#204).
  if (int arenas = reality::capMallocArenas()) std::cerr << "malloc arenas capped at " << arenas << '\n';
  try {
    int port = argc > 1 ? std::stoi(argv[1]) : 5301;
    std::string machinesDir = argc > 2 ? argv[2] : "../RealityEngine_Machines/machines";
    int vectorDimension = argc > 3 ? std::stoi(argv[3]) : (std::getenv("VECTOR_DIMENSION") ? std::stoi(std::getenv("VECTOR_DIMENSION")) : 7680);
    // RE_STRICT_STA=1 opts the corpus into life-safety STA enforcement at load.
    // Off by default to match the AI runtime's permissive production behaviour.
    LoadOptions loadOpts;
    if (const char* s = std::getenv("RE_STRICT_STA"); s && *s && std::string(s) != "0") loadOpts.strictSta = true;
    // Declares how each contended universal-vector position resolves. Loaded
    // before the corpus so the first step already arbitrates rather than
    // falling back (ARBITER_CONTRACT.md 5).
    ArbitrationRegistry::instance().load(machinesDir);

    http::Server server;
    RealityService service(machinesDir, vectorDimension, loadOpts);
    service.mount(server);
    server.listen(port);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "Reality Engine startup failed: " << e.what() << "\n";
    return 1;
  }
}
