// K-line capture (RealityEngine_CI#603, RealityEngine_CPP#178): the boundaries
// of SURFACE_SPEC "Boundaries", "Paths that dwell, fork or merge" and
// "Identity, clock and parity", on hand-built sequences, and the store.
#include "reality/kline.hpp"
#include "reality/reality.hpp"

using reality::kline::jcs;

#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <unistd.h>

using namespace reality;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond, what)                                                   \
  do {                                                                      \
    if (cond) std::cout << "  PASS: " << what << "\n";                     \
    else { std::cout << "  FAIL: " << what << "  (" #cond ")\n"; ++failures; } \
  } while (0)

namespace {

std::string event(const std::string& id, std::vector<int> values, bool initial,
                  std::vector<std::string> next, bool output) {
  std::string els;
  for (size_t i = 0; i < values.size(); ++i)
    els += (i ? "," : "") + (values[i] == -1 ? std::string("{\"value\":-1}")  // don't care: no threshold
                                             : std::string("{\"value\":") + std::to_string(values[i]) + ",\"threshold\":0.5}");
  std::string nx;
  for (size_t i = 0; i < next.size(); ++i) nx += (i ? "," : "") + std::string("\"") + next[i] + "\"";
  std::string out = output ? ",\"outputEvents\":[{\"id\":\"" + id + "-out\",\"vector\":[1,1]}]" : "";
  return "{\"id\":\"" + id + "\",\"elements\":[" + els + "],\"isInitial\":" + (initial ? "true" : "false") +
         (next.empty() ? "" : ",\"nextEventIds\":[" + nx + "]") + out + "}";
}

std::string machine(const std::string& name, int in, int out, const std::string& seq, const std::string& events) {
  return "{\"version\":\"1.0.0\",\"machine\":{\"name\":\"" + name + "\",\"description\":\"kline test\","
         "\"arbiterRule\":\"PASSTHROUGH\",\"matchAlgorithm\":\"gte\","
         "\"perceptualMapping\":{\"input\":{\"offset\":" + std::to_string(in) + ",\"length\":2},"
         "\"output\":{\"offset\":" + std::to_string(out) + ",\"length\":2}},"
         "\"sequences\":[{\"id\":\"" + seq + "\",\"name\":\"" + seq + "\",\"events\":[" + events + "]}]}}";
}

std::string ev(const std::string& id, std::vector<int> values, bool initial, std::vector<std::string> next,
               std::vector<int> out = {}) {
  std::string els;
  for (size_t i = 0; i < values.size(); ++i)
    els += (i ? "," : "") + (values[i] == -1 ? std::string("{\"value\":-1}")  // don't care: no threshold
                                             : std::string("{\"value\":") + std::to_string(values[i]) + ",\"threshold\":0.5}");
  std::string nx;
  for (size_t i = 0; i < next.size(); ++i) nx += (i ? "," : "") + std::string("\"") + next[i] + "\"";
  std::string ov;
  for (size_t i = 0; i < out.size(); ++i) ov += (i ? "," : "") + std::to_string(out[i]);
  return "{\"id\":\"" + id + "\",\"elements\":[" + els + "],\"isInitial\":" + (initial ? "true" : "false") +
         (next.empty() ? "" : ",\"nextEventIds\":[" + nx + "]") +
         (out.empty() ? "" : ",\"outputEvents\":[{\"id\":\"" + id + "-out\",\"vector\":[" + ov + "]}]") + "}";
}

std::string machine_at(const std::string& name, int in, int inLen, int out, int outLen, const std::string& seq,
                       const std::string& events) {
  return "{\"version\":\"1.0.0\",\"machine\":{\"name\":\"" + name + "\",\"description\":\"kline test\","
         "\"arbiterRule\":\"PASSTHROUGH\",\"matchAlgorithm\":\"gte\","
         "\"perceptualMapping\":{\"input\":{\"offset\":" + std::to_string(in) + ",\"length\":" + std::to_string(inLen) + "},"
         "\"output\":{\"offset\":" + std::to_string(out) + ",\"length\":" + std::to_string(outLen) + "}},"
         "\"sequences\":[{\"id\":\"" + seq + "\",\"name\":\"" + seq + "\",\"events\":[" + events + "]}]}}";
}

struct Rig {
  PerceptualSpaceRuntime rt{32};
  long long lamport = 1000;
  long long commit = 0;
  kline::Tracker tracker;
  std::vector<std::string> lines;

  explicit Rig(kline::Store store = kline::Store())
      : tracker("01a218ae-9950-76ed-aded-d4cf80228cf4", std::move(store), [this] { return ++lamport; }) {
    tracker.controls().capture = true;
    rt.onStepCommitted = [this](long step) {
      if (step < 0) { tracker.on_reset(); return; }
      ++commit;
      ++lamport;  // the step's own commit tick
      kline::StepView v;
      v.step = step;
      v.commit = commit;
      v.simulation = rt.committing_step();
      v.running = &rt.running_machines();
      v.isre = rt.last_isre();
      v.osre = rt.last_osre();
      const auto held = rt.held_snapshot();
      v.held = &held;
      v.fingerprint = std::string(64, 'a');
      tracker.on_step(v);
    };
  }
  void add(const std::string& json) { rt.add_machine(load_machine_from_json_string(json)); }
  void step(std::vector<std::pair<int, double>> cells) {
    Vector v(static_cast<size_t>(rt.dimension()), 0.0);
    for (auto [i, x] : cells) v[static_cast<size_t>(i)] = x;
    rt.process_immediate(v);
  }
  std::vector<Json> records() const {
    auto l = tracker.list(std::nullopt, std::nullopt, std::nullopt, 0, 1000);
    return l.at("klines").array();
  }
};

Json find(const std::vector<Json>& recs, const std::string& machine, const std::string& outcome, long openStep) {
  for (const auto& r : recs)
    if (r.at("kind").as_string("") != "splice" && r.at("focal").at("machine").as_string() == machine && r.at("outcome").as_string() == outcome &&
        static_cast<long>(r.at("open").at("step").as_number()) == openStep)
      return r;
  return nullptr;
}

std::vector<std::string> path_of(const Json& r) {
  std::vector<std::string> out;
  for (const auto& p : r.at("path").array()) {
    std::string e = p.at("event").as_string() + "@" + std::to_string(static_cast<long>(p.at("step").as_number()));
    const long rep = static_cast<long>(p.at("repeat").as_number());
    if (rep > 0) e += "x" + std::to_string(rep + 1);
    out.push_back(e);
  }
  return out;
}

// The splice from K-line `from` into K-line `into` (SURFACE_SPEC "Splices").
Json find_splice(const std::vector<Json>& recs, const std::string& from, const std::string& into) {
  for (const auto& r : recs)
    if (r.at("kind").as_string("") == "splice" && r.at("splice").at("from").at("kline").as_string() == from &&
        r.at("splice").at("into").at("kline").as_string() == into)
      return r;
  return nullptr;
}

size_t count_kind(const std::vector<Json>& recs, const std::string& kind) {
  size_t n = 0;
  for (const auto& r : recs) n += r.at("kind").as_string("") == kind;
  return n;
}

Json find_reason(const std::vector<Json>& recs, const std::string& machine, const std::string& reason, long openStep) {
  for (const auto& r : recs)
    if (r.at("focal").at("machine").as_string() == machine && r.at("open").at("reason").as_string() == reason &&
        static_cast<long>(r.at("open").at("step").as_number()) == openStep)
      return r;
  return nullptr;
}

long num(const Json& j) { return static_cast<long>(j.as_number()); }

}  // namespace

int main() {
  std::cout << "jcs, sha256, fingerprint\n";
  CHECK(kline::jcs(json::parse(R"({"b":1,"a":[true,null,"x\u0001"],"c":1.5e-7})")) ==
            R"({"a":[true,null,"x\u0001"],"b":1,"c":1.5e-7})",
        "JCS orders keys and keeps the minimal escapes");
  CHECK(kline::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of abc");
  {
    auto a = kline::corpus_fingerprint({{"B", json::parse(R"({"name":"B"})")}, {"A", json::parse(R"({"name":"A"})")}});
    auto b = kline::corpus_fingerprint({{"A", json::parse(R"({"name":"A"})")}, {"B", json::parse(R"({"name":"B"})")}});
    CHECK(a == b && a.size() == 64, "the fingerprint does not depend on load order");
  }

  std::cout << "linear: completed, sustain, sustain-end, abandoned\n";
  {
    Rig r;
    r.add(machine("Linear", 0, 10, "lin",
                  event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                      event("e2", {1, 1}, false, {}, true)));
    r.step({{0, 1}});              // 0: e0 departs
    r.step({{1, 1}});              // 1: e1
    r.step({{0, 1}, {1, 1}});      // 2: e2 completes
    r.step({{0, 1}, {1, 1}});      // 3: nothing passed e2 Active: the sustain ends
    r.step({});                    // 4: nothing
    r.step({{0, 1}});              // 5: departs again
    r.step({{0, 1}, {1, 1}});      // 6: e1 fails at element 0
    auto recs = r.records();
    Json c = find(recs, "Linear", "completed", 0);
    CHECK(c.is_object(), "a completed K-line opened at step 0");
    if (c.is_object()) {
      CHECK((path_of(c) == std::vector<std::string>{"e0@0", "e1@1", "e2@2"}), "its path is the episode");
      CHECK(static_cast<long>(c.at("close").at("step").as_number()) == 2, "it closes at the first final match");
      // A matched event keeps nothing (RealityEngine_CI#1028): e2 is not
      // Active at step 3, so its sustain is the completing step alone.
      CHECK(c.at("sustain").at("ended").as_bool() && static_cast<long>(c.at("sustain").at("through").as_number()) == 2,
            "the sustain is the completing step and ends at the next");
      CHECK(c.at("pairs").array().size() == 3, "one pair per step of the span");
      CHECK(c.at("difference").is_null() && c.at("reason").is_null(), "no difference, no reason");
    }
    Json a = find(recs, "Linear", "abandoned", 5);
    CHECK(a.is_object(), "the second departure is abandoned");
    if (a.is_object()) {
      const Json& d = a.at("difference");
      CHECK(d.at("expected").array()[0].as_string() == "e1", "difference names the held event");
      CHECK(static_cast<int>(d.at("elementIndex").as_number()) == 0 && static_cast<int>(d.at("cell").as_number()) == 0,
            "element 0, cell 0 failed");
      CHECK(d.at("comparator").as_string() == "gte" && d.at("threshold").as_number() == 0.5, "under gte at 0.5");
    }
    std::set<std::string> ids;
    for (const auto& x : recs) ids.insert(x.at("id").as_string());
    CHECK(ids.size() == recs.size(), "ids are unique");
    // The last step's delta (#972): step 6 abandons the K-line opened at 5.
    const auto& d = r.tracker.last_delta();
    CHECK(d.step == 6 && d.opened.empty() && d.sustainEnded.empty(), "step 6 opens nothing and ends no sustain");
    CHECK(d.closed.size() == 1 && a.is_object() && d.closed[0].at("id").as_string() == a.at("id").as_string() &&
              d.closed[0].at("outcome").as_string() == "abandoned" && num(d.closed[0].at("close").at("step")) == 6 &&
              d.closed[0].at("difference").is_object(),
          "the delta's close is the stored abandoned record, with its difference");
    CHECK(d.asserted.empty(), "nothing asserted at the abandoning step");
  }

  std::cout << "delta: opened, sustainEnded and what asserted (#972)\n";
  {
    Rig r;
    r.add(machine("Linear", 0, 10, "lin",
                  event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                      event("e2", {1, 1}, false, {}, true)));
    r.step({{0, 1}});  // 0: e0 departs
    {
      const auto& d = r.tracker.last_delta();
      CHECK(d.step == 0 && d.opened.size() == 1 && d.closed.empty(), "a departure is in the delta's opened");
      if (d.opened.size() == 1) {
        CHECK(d.opened[0].at("focal").at("machine").as_string() == "Linear" &&
                  d.opened[0].at("focal").at("sequence").as_string() == "lin" &&
                  num(d.opened[0].at("open").at("step")) == 0 &&
                  d.opened[0].at("open").at("reason").as_string() == "departure" &&
                  d.opened[0].at("continues").is_null() && !d.opened[0].object().count("chain") &&
                  !d.opened[0].object().count("fedBy"),
              "opened carries focal, open and continues; no chain or fedBy (re-kline/3)");
      }
    }
    r.step({{1, 1}});          // 1: e1
    r.step({{0, 1}, {1, 1}});  // 2: e2 completes
    const auto& d2 = r.tracker.last_delta();
    CHECK(d2.closed.size() == 1 && d2.closed[0].at("outcome").as_string() == "completed", "the completion closes");
    CHECK(d2.asserted.count({"Linear", "lin"}) == 1 && d2.closed.size() == 1 &&
              d2.asserted.at({"Linear", "lin"}) == d2.closed[0].at("id").as_string(),
          "the completed K-line asserted the step's output");
    r.step({{0, 1}, {1, 1}});  // 3: nothing passed e2 Active (RealityEngine_CI#1028)
    CHECK(r.tracker.last_delta().asserted.count({"Linear", "lin"}) == 0, "nothing asserts once the final event is inactive");
    CHECK(r.tracker.last_delta().sustainEnded.size() == 1, "the sustain's end is in the delta");
    r.step({});                // 4: nothing
    CHECK(r.tracker.last_delta().sustainEnded.empty(), "a sustain ends once");
  }

  std::cout << "one-event: opens and completes on one step; consecutive matches are sustain\n";
  {
    Rig r;
    r.add(machine("One", 2, 12, "one", event("o0", {1, 1}, true, {}, true)));
    r.step({{2, 1}, {3, 1}});  // 0: open + complete
    r.step({{2, 1}, {3, 1}});  // 1: sustain
    r.step({});                // 2: ends
    r.step({{2, 1}, {3, 1}});  // 3: a new K-line
    auto recs = r.records();
    CHECK(recs.size() == 2, "two K-lines: the sustain did not open a third");
    Json c = find(recs, "One", "completed", 0);
    CHECK(c.is_object() && static_cast<long>(c.at("close").at("step").as_number()) == 0, "m = n = 0");
    if (c.is_object())
      CHECK(static_cast<long long>(c.at("close").at("lamport").as_number()) ==
                static_cast<long long>(c.at("open").at("lamport").as_number()) + 1,
            "open and close are consecutive ticks");
    CHECK(find(recs, "One", "completed", 3).is_object(), "the next opens after a step without a match");
  }

  std::cout << "heldBefore: the held output regions before the K-line opened (RealityEngine_CI#1134)\n";
  {
    Rig r;
    r.add(machine("One", 2, 12, "one", event("o0", {1, 1}, true, {}, true)));
    r.step({{2, 1}, {3, 1}});  // 0: presents into [12,14), single-shot
    r.step({});                // 1: the region is held, its cells -1
    r.step({{2, 1}, {3, 1}});  // 2: a new K-line, opened over the held region
    auto recs = r.records();
    Json first = find(recs, "One", "completed", 0), second = find(recs, "One", "completed", 2);
    CHECK(first.is_object() && kline::jcs(first.at("heldBefore")) == "[]",
          "the first K-line opened over nothing held");
    CHECK(second.is_object() && kline::jcs(second.at("heldBefore")) ==
              R"([{"latched":[],"machine":"One","region":{"length":2,"offset":12}}])",
          "the second names One's held region, no cell latched");
  }

  std::cout << "dwell: one K-line holding a set of events\n";
  {
    Rig r;
    r.add(machine("Dwell", 4, 14, "dw",
                  event("d0", {1, 0}, true, {"d1"}, false) + "," + event("d1", {0, 1}, false, {"d1", "d2"}, false) +
                      "," + event("d2", {1, 1}, false, {}, true)));
    r.step({{4, 1}});           // 0: d0 departs, holds d1
    r.step({{5, 1}});           // 1: d1 dwells, holds d1 and d2
    r.step({{5, 1}});           // 2: d1 again; d2 fails and is re-activated
    r.step({{4, 1}, {5, 1}});   // 3: d2 completes
    auto recs = r.records();
    Json c = find(recs, "Dwell", "completed", 0);
    CHECK(c.is_object(), "the dwell completes as one K-line");
    if (c.is_object())
      CHECK((path_of(c) == std::vector<std::string>{"d0@0", "d1@1x2", "d2@3"}),
            "the dwell repeats one identical step: one run of two (reading 7)");
    CHECK(recs.size() == 1, "and no other K-line");
  }

  std::cout << "merge: the younger K-line is subsumed by the older\n";
  {
    Rig r;
    // Two open K-lines pass the same successor Active on one step: L1 on
    // m0 m1 m1b, L2 on mY mZ. The older claims m2; the younger's claim is
    // refused and, holding nothing, it is subsumed. A matched event keeps
    // nothing (RealityEngine_CI#1028), so a merge is two paths reaching one
    // event on the same step.
    r.add(machine("Merge", 6, 16, "mg",
                  event("m0", {1, 0}, true, {"m1"}, false) + "," + event("m1", {0, 1}, false, {"m1b"}, false) + "," +
                      event("m1b", {1, 1}, false, {"m2"}, false) + "," + event("mY", {0, 1}, true, {"mZ"}, false) + "," +
                      event("mZ", {1, 1}, false, {"m2"}, false) + "," + event("m2", {1, 0}, false, {}, true)));
    r.step({{6, 1}});           // 0: L1 departs on m0, holds m1
    r.step({{7, 1}});           // 1: L1 -> m1b; L2 departs on mY, holds mZ
    r.step({{6, 1}, {7, 1}});   // 2: L1's m1b and L2's mZ both pass m2 Active: L2 is subsumed
    r.step({{6, 1}});           // 3: L1's m2 completes
    auto recs = r.records();
    Json older = find(recs, "Merge", "completed", 0);
    Json younger = find(recs, "Merge", "subsumed", 1);
    CHECK(older.is_object() && (path_of(older) == std::vector<std::string>{"m0@0", "m1@1", "m1b@2", "m2@3"}),
          "the older completes and keeps the event");
    CHECK(younger.is_object() && (path_of(younger) == std::vector<std::string>{"mY@1", "mZ@2"}) &&
              num(younger.at("close").at("step")) == 2,
          "the younger is subsumed on the step of the merge");
    if (older.is_object() && younger.is_object())
      CHECK(younger.at("subsumedBy").as_string() == older.at("id").as_string(), "subsumedBy names the older");
  }

  std::cout << "reset: open K-lines close interrupted\n";
  {
    Rig r;
    r.add(machine("Linear", 0, 10, "lin",
                  event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                      event("e2", {1, 1}, false, {}, true)));
    r.step({{0, 1}});
    r.rt.reset();
    auto recs = r.records();
    Json i = find(recs, "Linear", "interrupted", 0);
    CHECK(i.is_object() && i.at("reason").as_string() == "reset", "closed interrupted, reason reset");
    CHECK(r.tracker.open_ids().empty(), "nothing is left open");
  }

  std::cout << "re-kline/3: kind, opening, window, interest\n";
  {
    Rig r;
    r.add(machine("Linear", 0, 10, "lin",
                  event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                      event("e2", {1, 1}, false, {}, true)));
    r.step({{0, 1}});
    r.step({{1, 1}});
    r.step({{0, 1}, {1, 1}});
    auto recs = r.records();
    Json c = find(recs, "Linear", "completed", 0);
    CHECK(c.is_object() && c.at("format").as_string() == "re-kline/4", "records are re-kline/4");
    if (c.is_object()) {
      CHECK(c.at("kind").as_string() == "episode" && c.at("open").at("reason").as_string() == "departure",
            "an episode that departed");
      CHECK(!c.object().count("chain") && !c.object().count("fedBy") && c.at("continues").is_null() &&
                c.at("episodes").array().empty(),
            "no chain or fedBy, continuing nothing");
      CHECK(num(c.at("window").at("maxSpan")) == 256 && c.at("window").at("quietSteps").is_null(), "the default window");
      const Json& in = c.at("interest");
      CHECK(in.at("rest").is_null(), "no step before it: the rest is the zero pair");
      CHECK(jcs(in.at("isre")) == "[[1,2],[2,1]]", "ISRE deviations 1, 1, 2 cells from rest: " + jcs(in.at("isre")));
      CHECK(jcs(in.at("osre")) == "[[0,2],[2,1]]", "OSRE deviations 0, 0, 2: " + jcs(in.at("osre")));
    }
  }

  std::cout << "loops stay inside the K-line: a b b a c\n";
  {
    Rig r;
    r.add(machine_at("Loop", 0, 2, 2, 1, "loop",
                     ev("a", {1, 1}, true, {"b", "c"}) + "," + ev("b", {1, 0}, false, {"b", "a"}) + "," +
                         ev("c", {0, 1}, false, {}, {1})));
    r.step({{0, 1}, {1, 1}});  // 0: a departs, holds b and c
    r.step({{0, 1}});          // 1: b; it dwells and holds a (re-entry)
    r.step({{0, 1}});          // 2: b again
    r.step({{0, 1}, {1, 1}});  // 3: a, held: advances the K-line, opens nothing
    r.step({{1, 1}});          // 4: c completes
    auto recs = r.records();
    Json c = find(recs, "Loop", "completed", 0);
    CHECK(c.is_object(), "one K-line completes the loop");
    if (c.is_object())
      CHECK((path_of(c) == std::vector<std::string>{"a@0", "b@1x2", "a@3", "c@4"}),
            "its path is the word a b b a c, the dwell one run");
    CHECK(recs.size() == 1, "the return to the initial event opened no departure");
  }

  std::cout << "entry: capture turned on mid-drive opens the path in flight\n";
  {
    Rig r;
    r.add(machine("Linear", 0, 10, "lin",
                  event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                      event("e2", {1, 1}, false, {}, true)));
    r.tracker.controls().capture = false;
    r.step({{0, 1}});  // 0: e0 departs, unobserved
    r.tracker.start_capture();
    r.tracker.set_baseline(r.rt.running_machines());
    r.step({{1, 1}});          // 1: e1, held by an entry
    r.step({{0, 1}, {1, 1}});  // 2: e2 completes it
    auto recs = r.records();
    Json e = find_reason(recs, "Linear", "entry", 1);
    CHECK(e.is_object() && e.at("outcome").as_string() == "completed", "an entry opens at step 1 and completes");
    if (e.is_object()) CHECK((path_of(e) == std::vector<std::string>{"e1@1", "e2@2"}), "its path starts in flight");
  }

  std::cout << "windowed: a path longer than klineMaxSpan, and a contiguous continuation\n";
  {
    Rig r;
    r.add(machine_at("Long", 0, 2, 2, 1, "long",
                     ev("l1", {1, 1}, true, {"l2"}) + "," + ev("l2", {1, 0}, false, {"l3"}) + "," +
                         ev("l3", {0, 1}, false, {"l4"}) + "," + ev("l4", {1, 0}, false, {"l5"}) + "," +
                         ev("l5", {0, 1}, false, {"l6"}) + "," + ev("l6", {0, 0}, false, {}, {1})));
    r.tracker.controls().maxSpan = 3;
    r.step({{0, 1}, {1, 1}});      // 0
    r.tracker.controls().maxSpan = 100;  // opened under 3: it keeps 3
    r.step({{0, 1}});              // 1
    r.step({{1, 1}});              // 2: windowed
    r.step({{0, 1}});              // 3: the continuation's first match
    r.step({{1, 1}});              // 4
    r.step({});                    // 5: l6 completes
    auto recs = r.records();
    Json w = find(recs, "Long", "windowed", 0);
    Json c = find_reason(recs, "Long", "continuation", 3);
    CHECK(w.is_object() && num(w.at("close").at("step")) == 2, "closes windowed at its third step");
    CHECK(w.is_object() && num(w.at("window").at("maxSpan")) == 3, "under the window it opened with");
    CHECK(c.is_object() && c.at("outcome").as_string() == "completed", "the continuation completes the path");
    if (w.is_object() && c.is_object()) {
      CHECK(c.at("continues").as_string() == w.at("id").as_string(), "continues names it");
      CHECK(jcs(c.at("activeBefore")) == jcs(w.at("activeAfter")), "contiguous: activeBefore is its activeAfter");
      CHECK(num(c.at("window").at("maxSpan")) == 100, "the continuation opened under the changed window");
      CHECK(num(c.at("interest").at("rest")) == 2, "its rest is the predecessor's close step (reading 2)");
    }
  }

  std::cout << "splices: RS1 into RS2, and RS2 back into RS1 (RealityEngine_CI#1103)\n";
  {
    Rig r;
    r.add(machine_at("RS1", 0, 2, 2, 1, "rs1",
                     ev("a", {1, 0}, true, {"b"}) + "," + ev("b", {1, 0}, false, {"b", "c"}, {1}) + "," +
                         ev("c", {0, 1}, false, {}, {0})));
    r.add(machine_at("RS2", 2, 1, 1, 1, "rs2", ev("a2", {1}, true, {"b2"}) + "," + ev("b2", {1}, false, {}, {1})));
    r.step({{0, 1}});          // 0: RS1 departs (X)
    r.step({{0, 1}});          // 1: X's milestone b writes cell 2 = 1
    r.step({{0, 1}, {2, 1}});  // 2: RS2 departs on a2 (Y), which reads cell 2: X splices into Y
    r.step({{0, 1}, {2, 1}});  // 3: Y completes on b2, writing cell 1 = 1, RS1's input
    r.step({{1, 1}});          // 4: X's c reads cell 1: Y splices into X, and X completes
    auto recs = r.records();
    Json x = find(recs, "RS1", "completed", 0);
    Json y = find(recs, "RS2", "completed", 2);
    CHECK(x.is_object() && num(x.at("close").at("step")) == 4, "RS1's K-line runs on and completes at step 4");
    CHECK(y.is_object() && num(y.at("close").at("step")) == 3, "RS2's K-line completes at step 3");
    for (const auto& rec : recs) {
      CHECK(rec.at("outcome").as_string() != "fed-back", "nothing closes fed-back");
      CHECK(rec.at("open").at("reason").as_string("") != "feedback", "nothing opens on feedback");
    }
    if (x.is_object() && y.is_object()) {
      const std::string xi = x.at("id").as_string(), yi = y.at("id").as_string();
      Json xy = find_splice(recs, xi, yi);
      CHECK(xy.is_object(), "X splices into Y");
      if (xy.is_object()) {
        CHECK(xy.at("format").as_string() == "re-kline/4" && xy.at("outcome").as_string() == "completed",
              "a re-kline/3 splice record with Y's outcome");
        CHECK(num(xy.at("splice").at("step")) == 2 && jcs(xy.at("splice").at("cells")) == "[[2,1]]",
              "at step 2, on cell 2 = 1: " + jcs(xy.at("splice")));
        CHECK(num(xy.at("open").at("step")) == 0 && xy.at("open").at("reason").as_string() == "splice" &&
                  num(xy.at("close").at("step")) == 3,
              "it opens with X and closes with Y");
        CHECK((path_of(xy) == std::vector<std::string>{"a@0", "b@1", "a2@2", "b2@3"}),
              "X's path through step 1, then Y's from step 2");
        CHECK(xy.at("focal").at("machine").as_string() == "RS2", "its focal is Y's");
      }
      Json yx = find_splice(recs, yi, xi);
      CHECK(yx.is_object(), "Y splices back into X: feedback is another splice");
      if (yx.is_object()) {
        CHECK(num(yx.at("splice").at("step")) == 4 && jcs(yx.at("splice").at("cells")) == "[[1,1]]",
              "at step 4, on cell 1 = 1: " + jcs(yx.at("splice")));
        CHECK((path_of(yx) == std::vector<std::string>{"a2@2", "b2@3", "c@4"}), "Y's path, then X's c");
        CHECK(num(yx.at("open").at("step")) == 2 && num(yx.at("close").at("step")) == 4,
              "it opens with Y and closes with X");
      }
      // X kept its path: the splices mutated nothing.
      CHECK(!x.object().count("splice") && !y.object().count("splice") && path_of(x).front() == "a@0" &&
                path_of(x).back() == "c@4" && x.at("kind").as_string() == "episode",
            "X's and Y's own records carry no splice: the splices mutated neither");
      if (xy.is_object())
        CHECK(xy.at("splice").at("change").as_string() == "machine" &&
                  xy.at("splice").at("from").at("machine").as_string() == "RS1" &&
                  xy.at("splice").at("from").at("sequence").as_string() == "rs1" &&
                  xy.at("splice").at("into").at("machine").as_string() == "RS2" &&
                  xy.at("splice").at("into").at("sequence").as_string() == "rs2" &&
                  xy.at("splice").at("from").at("domain").is_null() && xy.at("splice").at("into").at("domain").is_null(),
              "the splice point names the machine change: RS1/rs1 -> RS2/rs2, one (undeclared) domain");
    }
    if (std::getenv("KLINE_DUMP"))
      for (const auto& rec : recs) std::cerr << jcs(rec) << "\n";
  }

  std::cout << "splices: the machine change at the splice point (owner, 2026-12-20)\n";
  {
    // Two CESs of one machine: p writes cell 11, which q reads.
    Rig r;
    const std::string two =
        "{\"version\":\"1.0.0\",\"machine\":{\"name\":\"Two\",\"description\":\"kline test\","
        "\"metadata\":{\"domain\":\"alpha\"},\"arbiterRule\":\"PASSTHROUGH\",\"matchAlgorithm\":\"gte\","
        "\"perceptualMapping\":{\"input\":{\"offset\":10,\"length\":2},\"output\":{\"offset\":11,\"length\":1}},"
        "\"sequences\":[{\"id\":\"p\",\"name\":\"p\",\"events\":[" +
        ev("p1", {1, -1}, true, {"p2"}) + "," + ev("p2", {1, -1}, false, {}, {1}) +
        "]},{\"id\":\"q\",\"name\":\"q\",\"events\":[" + ev("q1", {-1, 1}, true, {"q2"}) + "," +
        ev("q2", {-1, 1}, false, {}, {1}) + "]}]}}";
    r.add(two);
    r.step({{10, 1}});  // 0: p departs (P)
    r.step({{10, 1}});  // 1: P completes on p2, writing cell 11
    r.step({{11, 1}});  // 2: q departs on q1, which reads cell 11: P splices into Q
    r.step({{11, 1}});  // 3: Q completes
    auto recs = r.records();
    Json pk = find(recs, "Two", "completed", 0);
    Json qk = find(recs, "Two", "completed", 2);
    Json sp = pk.is_object() && qk.is_object() ? find_splice(recs, pk.at("id").as_string(), qk.at("id").as_string()) : Json(nullptr);
    CHECK(sp.is_object(), "a splice between two CESs of one machine");
    if (sp.is_object()) {
      const Json& m = sp.at("splice");
      CHECK(m.at("change").as_string() == "sequence" && m.at("from").at("machine").as_string() == "Two" &&
                m.at("from").at("sequence").as_string() == "p" && m.at("into").at("machine").as_string() == "Two" &&
                m.at("into").at("sequence").as_string() == "q" && m.at("from").at("domain").as_string() == "alpha" &&
                m.at("into").at("domain").as_string() == "alpha",
            "change is sequence: Two/p -> Two/q in alpha: " + jcs(m));
      CHECK((path_of(sp) == std::vector<std::string>{"p1@0", "p2@1", "q1@2", "q2@3"}), "P's path, then Q's");
    }
  }
  {
    // Two machines in different domains: D1 writes cell 21, which D2 reads.
    Rig r;
    auto dom = [](std::string json, const std::string& d) {
      const std::string at = "\"description\":\"kline test\",";
      return json.replace(json.find(at), at.size(), at + "\"metadata\":{\"domain\":\"" + d + "\"},");
    };
    r.add(dom(machine_at("D1", 20, 1, 21, 1, "d1", ev("d1a", {1}, true, {"d1b"}) + "," + ev("d1b", {1}, false, {}, {1})), "alpha"));
    r.add(dom(machine_at("D2", 21, 1, 22, 1, "d2", ev("d2a", {1}, true, {"d2b"}) + "," + ev("d2b", {1}, false, {}, {1})), "beta"));
    r.step({{20, 1}});  // 0: D1 departs
    r.step({{20, 1}});  // 1: D1 completes, writing cell 21
    r.step({{21, 1}});  // 2: D2 departs on d2a, which reads cell 21
    r.step({{21, 1}});  // 3: D2 completes
    auto recs = r.records();
    Json a = find(recs, "D1", "completed", 0);
    Json b = find(recs, "D2", "completed", 2);
    Json sp = a.is_object() && b.is_object() ? find_splice(recs, a.at("id").as_string(), b.at("id").as_string()) : Json(nullptr);
    CHECK(sp.is_object() && sp.at("splice").at("change").as_string() == "domain" &&
              sp.at("splice").at("from").at("domain").as_string() == "alpha" &&
              sp.at("splice").at("into").at("domain").as_string() == "beta",
          "change is domain: D1 in alpha -> D2 in beta");
  }

  std::cout << "self-feed is one member, one run\n";
  {
    Rig r;
    r.add(machine_at("Self", 0, 2, 1, 1, "self",
                     ev("s1", {1, 0}, true, {"s2"}) + "," + ev("s2", {1, 1}, false, {"s2", "s3"}, {1}) + "," +
                         ev("s3", {0, 0}, false, {}, {0})));
    r.step({{0, 1}});          // 0: departs
    r.step({{0, 1}, {1, 1}});  // 1: s2 writes its own input cell 1
    r.step({{0, 1}, {1, 1}});  // 2
    r.step({{0, 1}, {1, 1}});  // 3
    r.step({});                // 4: s3 completes
    auto recs = r.records();
    Json c = find(recs, "Self", "completed", 0);
    CHECK(c.is_object(), "it completes");
    if (c.is_object())
      CHECK((path_of(c) == std::vector<std::string>{"s1@0", "s2@1x3", "s3@4"}), "the held s2 is one run of three");
    CHECK(count_kind(recs, "splice") == 0, "self-feed never splices");
    CHECK(recs.size() == 1, "and no other K-line");
  }


  std::cout << "flow windows: quiescent, with and without an episode; windowed and its continuation\n";
  {
    Rig r;
    r.add(machine_at("Flow", 0, 2, 2, 1, "flow-seq",
                     ev("f1", {1, 1}, true, {"f2"}) + "," + ev("f2", {1, 0}, false, {}, {1})));
    r.tracker.controls().flowCapture = true;
    r.step({{0, 1}});  // 0: one cell moves, nothing matches: a flow K-line opens
    for (int i = 0; i < 4; ++i) r.step({});  // 1: settles; 2..4 quiet: quiescent at 4
    r.step({{0, 1}, {1, 1}});  // 5: f1 departs an episode; the flow K-line opens
    r.step({{0, 1}});          // 6: f2 completes it
    for (int i = 0; i < 4; ++i) r.step({});  // 7: f2 fails; 8..10 quiet
    auto recs = r.records();
    Json a = find(recs, "Flow", "quiescent", 0);
    CHECK(a.is_object(), "a flow K-line with no episode closes quiescent");
    if (a.is_object()) {
      CHECK(a.at("kind").as_string() == "flow" && a.at("focal").at("sequence").is_null(), "kind flow, no sequence");
      CHECK(num(a.at("close").at("step")) == 4 && a.at("episodes").array().empty() && a.at("path").array().empty(),
            "it closes at the third quiet step, with no episode and no path");
      CHECK(num(a.at("window").at("quietSteps")) == 3, "under quietSteps 3");
      CHECK(jcs(a.at("interest")) == R"({"isre":[[0,4],[1,1]],"osre":[[0,5]],"rest":null})",
            "its interest against the zero pair: " + jcs(a.at("interest")));
    }
    Json b = find(recs, "Flow", "quiescent", 5);
    Json e = find(recs, "Flow", "completed", 5);
    CHECK(b.is_object() && e.is_object(), "a flow K-line holds the episode that opened inside it");
    if (b.is_object() && e.is_object()) {
      CHECK(num(b.at("close").at("step")) == 10, "it closes quiescent at step 10");
      CHECK(jcs(b.at("episodes")) == "[\"" + e.at("id").as_string() + "\"]", "episodes names the episode");
      CHECK(jcs(b.at("path")).find("\"sequence\":\"flow-seq\"") != std::string::npos &&
                (path_of(b) == std::vector<std::string>{"f1@5", "f2@6"}),
            "its path holds both matches, each naming its sequence: " + jcs(b.at("path")));
      CHECK(num(b.at("interest").at("rest")) == 4, "its rest is the step the machine settled at");
      CHECK(e.at("kind").as_string() == "episode", "the episode is an episode");
    }
  }
  {
    Rig r;
    r.add(machine_at("Flow", 0, 2, 2, 1, "flow-seq",
                     ev("f1", {1, 1}, true, {"f2"}) + "," + ev("f2", {1, 0}, false, {}, {1})));
    r.tracker.controls().flowCapture = true;
    r.tracker.controls().maxSpan = 2;
    r.step({{0, 1}});  // 0: opens
    r.step({{1, 1}});  // 1: windowed at its second step
    r.step({{0, 1}});  // 2: the continuation
    r.tracker.controls().flowCapture = false;  // open flow K-lines run on (reading 21)
    for (int i = 0; i < 4; ++i) r.step({});
    auto recs = r.records();
    Json w = find(recs, "Flow", "windowed", 0);
    Json c = find_reason(recs, "Flow", "continuation", 2);
    CHECK(w.is_object() && c.is_object(), "a flow K-line closes windowed and a continuation carries it on");
    if (w.is_object() && c.is_object()) {
      CHECK(c.at("continues").as_string() == w.at("id").as_string() && c.at("kind").as_string() == "flow",
            "the continuation is a flow K-line continuing it");
      CHECK(jcs(c.at("activeBefore")) == jcs(w.at("activeAfter")), "contiguous");
    }
  }
  std::cout << "CESs that are not disjoint are refused\n";
  {
    bool refused = false;
    try {
      load_machine_from_json_string(
          "{\"version\":\"1.0.0\",\"machine\":{\"name\":\"ND\",\"perceptualMapping\":{\"input\":{\"offset\":0,\"length\":1},"
          "\"output\":{\"offset\":1,\"length\":1}},\"sequences\":["
          "{\"id\":\"one\",\"events\":[" + ev("x", {1}, true, {"y"}) + "]},"
          "{\"id\":\"two\",\"events\":[" + ev("y", {1}, true, {}, {1}) + "]}]}}");
    } catch (const NotDisjoint& e) {
      refused = e.machine == "ND" && e.events == std::vector<std::string>{"y"};
    }
    CHECK(refused, "a next-active list into another CES is refused, naming the event");
  }

  std::cout << "store: durable, and a restart closes the checkpoint as shutdown\n";
  {
    const fs::path dir = fs::temp_directory_path() / ("kline-test-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    {
      Rig r{kline::Store(dir)};
      r.add(machine("Linear", 0, 10, "lin",
                    event("e0", {1, 0}, true, {"e1"}, false) + "," + event("e1", {0, 1}, false, {"e2"}, false) + "," +
                        event("e2", {1, 1}, false, {}, true)));
      r.step({{0, 1}});
      r.step({{1, 1}});
      r.step({{0, 1}, {1, 1}});  // completed
      r.step({{0, 1}});          // a new one, left open
      CHECK(fs::exists(dir / "open.json"), "the open table is checkpointed");
    }
    {
      // Opening a store reads nothing; its first use does (owner ruling
      // 2026-12-02, SURFACE_SPEC "The K-line store", loading on demand).
      kline::Store lazy(dir);
      CHECK(!lazy.loaded(), "opening a store reads none of it");
      CHECK(lazy.records().size() == 1, "its first use reads it: the completed K-line is there");
      CHECK(lazy.loaded(), "and it is loaded from then on");
    }
    {
      // Capture on at boot starts at the first step, not at boot.
      long long lamport = 4000;
      kline::Tracker t("01a218ae-9950-76ed-aded-d4cf80228cf4", kline::Store(dir), [&] { return ++lamport; });
      t.start_capture_on_demand();
      CHECK(t.controls().capture, "capture on at boot reports on");
      CHECK(!t.store().loaded(), "and has read no part of the store");
    }
    {
      long long lamport = 5000;
      kline::Tracker t("01a218ae-9950-76ed-aded-d4cf80228cf4", kline::Store(dir), [&] { return ++lamport; });
      t.controls().capture = true;
      t.recover();
      auto recs = t.list(std::nullopt, std::nullopt, std::nullopt, 0, 1000).at("klines").array();
      CHECK(recs.size() == 2, "the completed K-line survived, and the open one was closed");
      Json s = find(recs, "Linear", "interrupted", 3);
      CHECK(s.is_object() && s.at("reason").as_string() == "shutdown", "closed interrupted, reason shutdown");
      if (s.is_object()) CHECK(s.at("feedbackTruncated").as_bool(), "without the ring it says its scope is cut short");
      std::string bundle = t.export_bundle({}, 0, {});
      auto nl = bundle.find('\n');
      Json header = json::parse(bundle.substr(0, nl));
      CHECK(header.at("format").as_string() == "re-kline-bundle/4", "an export is a re-kline-bundle/4");
      CHECK(num(header.at("controls").at("klineMaxSpan")) == 256, "its controls carry klineMaxSpan");
      CHECK(header.at("sha256").as_string() == kline::sha256_hex(bundle.substr(nl + 1)),
            "its sha256 covers the lines after the header");
    }
    fs::remove_all(dir);
  }

  // The budget warning reaches /api/health through the store's cache, which
  // any thread can read without the engine's lock (SURFACE_SPEC "The K-line
  // store", budget): cached by a budget check, cleared once the segment is
  // exported and evicted, and naming the budget's own control.
  {
    fs::path dir = fs::temp_directory_path() / ("kline-warn-" + std::to_string(getpid()));
    fs::remove_all(dir);
    kline::Store store(dir);
    store.append({Json::Object{{"format", "re-kline/1"}, {"id", "a:1"}, {"close", Json::Object{{"commit", 1.0}}}}}, "fp-a", 1);
    store.append({Json::Object{{"format", "re-kline/1"}, {"id", "a:2"}, {"close", Json::Object{{"commit", 2.0}}}}}, "fp-b", 2);
    kline::Controls c;
    c.storeMaxBytes = 0;
    CHECK(store.cached_warnings().empty(), "no warning before a budget check");
    store.enforce_budget(c);
    auto w = store.cached_warnings();
    CHECK(w.size() == 1 && w[0].rfind("klineStoreMaxBytes reached", 0) == 0,
          "a sealed, unexported segment over budget is kept and warned about");
    std::set<std::string> all;
    for (const auto& m : store.records()) all.insert(m.segment);
    store.mark_exported(all);
    store.enforce_budget(c);
    CHECK(store.cached_warnings().empty(), "exported and evicted, the warning clears");
    kline::Controls pe = c;
    pe.budgetName = "isreStoreMaxBytes";
    kline::Store second(dir / "pe");
    second.append({Json::Object{{"format", "re-isre-composition/1"}, {"re", Json::Object{{"commit", 1.0}}}}}, "f1", 1);
    second.append({Json::Object{{"format", "re-isre-composition/1"}, {"re", Json::Object{{"commit", 2.0}}}}}, "f2", 2);
    second.enforce_budget(pe);
    CHECK(!second.cached_warnings().empty() && second.cached_warnings()[0].rfind("isreStoreMaxBytes reached", 0) == 0,
          "the composition store names its own budget");
    fs::remove_all(dir);
  }

  std::cout << (failures == 0 ? "kline: all passed\n" : "kline: FAILURES\n");
  return failures == 0 ? 0 : 1;
}
