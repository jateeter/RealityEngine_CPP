#include "reality/clone_space.hpp"
#include "reality/reality.hpp"
#include "reality/instance_clock.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <random>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace reality;

// ── output merge fold ────────────────────────────────────────────────────────
//
// The specification these check against is
// RealityEngine_CI/scripts/experiment-mv-transforms.py, which verifies the same
// properties by exhaustion in Python. Restating them here rather than trusting
// the port is the point: the fold is what every runtime presents to the
// Perception Engine, and a C++ fold that agrees with the reference on the
// worked examples but not on the whole chain is exactly the class of drift that
// produced RealityEngine_CI#154 and #158.

// Fold a collection of scalar chain values, one cell wide — the shape the
// specification's property checks are written over.
static long long fold_scalar(const std::vector<long long>& values,
                             OutputMergeTransformation t,
                             std::optional<int> chainTop) {
  std::vector<Vector> outputs;
  outputs.reserve(values.size());
  for (long long v : values) outputs.push_back(Vector{static_cast<double>(v)});
  auto folded = fold_outputs(outputs, t, chainTop);
  assert(folded.has_value() && folded->size() == 1);
  return static_cast<long long>((*folded)[0]);
}

// Step `combo` as an odometer over the chain {0..k}. Returns false once it
// wraps, i.e. once every collection of that size has been visited.
static bool next_combination(std::vector<long long>& combo, long long k) {
  for (size_t i = 0; i < combo.size(); ++i) {
    if (++combo[i] <= k) return true;
    combo[i] = 0;
  }
  return false;
}

// Closure, symmetry, no-fabrication and idempotence, exhaustively over the
// chain {0..3} for collections up to n=4.
//
// Symmetry is the load-bearing one. The collection of potential outputs carries
// no order and the runtimes enumerate it differently, so an order-dependent
// fold would present a different vector per runtime for the same corpus.
static void verify_mv_transform_properties() {
  constexpr long long k = 3;
  const OutputMergeTransformation transforms[] = {
    OutputMergeTransformation::Meet,
    OutputMergeTransformation::Join,
    OutputMergeTransformation::StrongConjunction,
    OutputMergeTransformation::StrongDisjunction,
    OutputMergeTransformation::DiscreteMedian,
  };
  // Meet, join and median return one of their contributors and are idempotent.
  // The Łukasiewicz pair is neither, by design, and is not checked for either.
  const auto returns_a_contributor = [](OutputMergeTransformation t) {
    return t == OutputMergeTransformation::Meet ||
           t == OutputMergeTransformation::Join ||
           t == OutputMergeTransformation::DiscreteMedian;
  };

  for (const auto t : transforms) {
    for (size_t n = 1; n <= 4; ++n) {
      std::vector<long long> combo(n, 0);
      do {
        const long long got = fold_scalar(combo, t, static_cast<int>(k));

        // Closure — the fold may not leave the chain.
        assert(got >= 0 && got <= k);

        // Symmetry — invariant under every permutation of the collection.
        std::vector<long long> perm = combo;
        std::sort(perm.begin(), perm.end());
        do {
          assert(fold_scalar(perm, t, static_cast<int>(k)) == got);
        } while (std::next_permutation(perm.begin(), perm.end()));

        // No fabrication — stronger than closure. Bitwise or of 1 and 2 is 3,
        // inside the chain but asserted by nobody; on a severity ladder that
        // invents a rung.
        if (returns_a_contributor(t)) {
          assert(std::find(combo.begin(), combo.end(), got) != combo.end());
        }
      } while (next_combination(combo, k));

      if (returns_a_contributor(t)) {
        for (long long x = 0; x <= k; ++x) {
          assert(fold_scalar(std::vector<long long>(n, x), t, static_cast<int>(k)) == x);
        }
      }
    }
  }
}

// ⊙ is the De Morgan dual of ⊕ under ¬x = k − x, as the Łukasiewicz definition
// requires. Checked rather than assumed because the two are implemented
// independently here — ⊙ from its closed form, ⊕ from a saturating sum — and
// nothing else would catch one of them drifting.
static void verify_de_morgan_duality() {
  constexpr long long k = 3;
  for (size_t n = 1; n <= 4; ++n) {
    std::vector<long long> combo(n, 0);
    do {
      const long long direct =
        fold_scalar(combo, OutputMergeTransformation::StrongConjunction, static_cast<int>(k));
      std::vector<long long> negated;
      negated.reserve(n);
      for (long long x : combo) negated.push_back(k - x);
      const long long dual =
        k - fold_scalar(negated, OutputMergeTransformation::StrongDisjunction, static_cast<int>(k));
      assert(direct == dual);
    } while (next_combination(combo, k));
  }
}

static Machine make_rs_like_machine() {
  PerceptualMapping mapping{{0, 2}, {10, 2}};
  Machine m("Test Machine", "smoke test", ArbiterRule::Passthrough, mapping, "machine-test");
  CriticalEventSequence seq("A then output", "seq-test");

  RealityEvent start({VectorElement{1.0, ComparatorType::Gte, 0.5}, VectorElement{0.0, ComparatorType::Gte, 0.5}}, true, "start");
  start.add_next_vector("terminal");

  RealityEvent terminal({VectorElement{0.0, ComparatorType::Gte, 0.5}, VectorElement{1.0, ComparatorType::Gte, 0.5}}, false, "terminal");
  terminal.add_output_vector({"out", {1.0, 0.0}, {{"description", "terminal fired"}}, now_ms(), {}});

  seq.add_vector(start);
  seq.add_vector(terminal);
  m.add_sequence(seq);
  return m;
}

static Machine make_output_machine(const std::string& id, double outputValue) {
  PerceptualMapping mapping{{0, 1}, {20, 1}};
  Machine m("Output " + id, "deterministic merge test", ArbiterRule::Passthrough, mapping, id);
  CriticalEventSequence seq("Immediate output", "seq-" + id);

  RealityEvent start({VectorElement{1.0, ComparatorType::Gte, 0.5}}, true, "start-" + id);
  start.add_output_vector({"out-" + id, {outputValue}, {{"description", "merge policy output"}}, now_ms(), {}});

  seq.add_vector(start);
  m.add_sequence(seq);
  return m;
}

// ── the fold in the machine's atomic step ────────────────────────────────────
//
// FOLD_PLACEMENT.md, "Implementation contract". The fold used to sit beside the
// machine's step rather than in it: its result was reported as
// mergedOutputVector and the arbiter still resolved the unfolded collection, so
// a machine with seven completed Reality Events contributed seven values to the
// same cell and the CELL arbiter settled contention that belonged to the
// MACHINE. FallDetection resolved to 2.0 on C++ and LSP and 0.0 on Scala that
// way — neither the maximum nor the minimum (RealityEngine_CI#154).
//
// The four properties below are the ones that can be got wrong silently.

// A machine whose sequences all match the same one-cell input and each assert
// their own output over the machine's output region. `outputs` is keyed by
// sequence id so a test can control which sequence sorts where — the tie-break
// and the severity join are only distinguishable when the winner is NOT the
// first sequence enumerated.
static Machine make_multi_sequence_machine(const std::string& id,
                                           const std::map<std::string, Vector>& outputs,
                                           int outputOffset,
                                           int outputLength) {
  PerceptualMapping mapping{{0, 1}, {outputOffset, outputLength}};
  Machine m("Multi " + id, "fold placement test", ArbiterRule::Passthrough, mapping, id);
  for (const auto& [sequenceId, values] : outputs) {
    CriticalEventSequence seq("seq " + sequenceId, sequenceId);
    RealityEvent start({VectorElement{1.0, ComparatorType::Gte, 0.5}}, true, sequenceId + "-v1");
    start.add_output_vector({sequenceId + "-out", values, {}, now_ms(), {}});
    seq.add_vector(start);
    m.add_sequence(seq);
  }
  return m;
}

static Vector fire_at(int dimension) {
  Vector v(static_cast<size_t>(dimension), 0.0);
  v[0] = 1.0;
  return v;
}

// A machine that fired exactly one CES must reach arbitration exactly as it did
// before the fold moved: the same values, in one operation, under the same
// governance. That property is what leaves the overwhelming majority of the
// 1328-machine corpus — 1113 of them have no overlapping CES outputs at all —
// untouched by the move (FOLD_PLACEMENT.md 8).
static void verify_single_contributor_is_byte_identical() {
  const Vector asserted{1.0, 0.0};
  Machine m = make_multi_sequence_machine("machine-solo", {{"solo-seq", asserted}}, 20, 2);
  m.metadata["triggerConfig"] = json::parse(R"({"rules":[
    {"sequenceId":"solo-seq","outputMatches":[1,0],"ragStatusCode":"GREEN",
     "processStatus":"ok","description":"solo"}
  ]})");

  PerceptualSpaceRuntime sim(32);
  sim.add_machine(m);
  auto step = sim.process_immediate(fire_at(32));

  assert(step.mergeBatch.size() == 1);
  const auto& op = step.mergeBatch[0];
  assert(op.machineId == "machine-solo");
  // The pre-move engine put the sequence's own asserted values into the
  // operation. Folding a one-element collection under "or" over a binary output
  // returns them unchanged, so this comparison IS the byte-identity claim.
  assert(op.values == asserted);
  assert((op.sequenceIds == std::vector<std::string>{"solo-seq"}));
  assert(op.region.offset == 20 && op.region.length == 2);
  // One computation, not two: what the PE reads and what arbitration receives
  // are the same vector. They were separately computed while the fold sat
  // beside the step.
  const auto& msr = step.machineResults.at("machine-solo");
  assert(msr.mergedOutputVector.has_value());
  assert(*msr.mergedOutputVector == op.values);
  // Governance is that one sequence's own decision, unchanged.
  assert(op.governance.has_value());
  assert(op.governance->sequenceId == "solo-seq");
  assert(op.governance->ragStatusCode == "GREEN");
  assert(op.governance->processStatus == "ok");
  // And it still commits to the space at the machine's output region.
  assert(step.perceptualSpace[20] == 1.0);
  assert(step.perceptualSpace[21] == 0.0);
}

// Governance for a folded contribution is the JOIN over the contributors'
// severity ranks, resolved per sequence against that sequence's own asserted
// values (FOLD_PLACEMENT.md 3). Two things have to hold and neither is implied
// by the other: severity beats enumeration order, and the winner's
// PagingDecision travels WHOLE.
static void verify_governance_join() {
  // GREEN sorts first, RED sorts last. An implementation that took the first
  // resolved decision — or the last — passes one of these cases and fails the
  // other; only the join passes both.
  Machine m = make_multi_sequence_machine("machine-join", {
      {"a-low",  Vector{1.0, 0.0}},
      {"m-mid",  Vector{0.0, 1.0}},
      {"z-high", Vector{1.0, 1.0}},
  }, 20, 2);
  m.metadata["triggerConfig"] = json::parse(R"({"rules":[
    {"sequenceId":"a-low", "outputMatches":[1,0],"ragStatusCode":"GREEN",
     "processStatus":"ok","description":"low","governance":{"ownerTeam":"team-low"}},
    {"sequenceId":"m-mid", "outputMatches":[0,1],"ragStatusCode":"AMBER",
     "processStatus":"warning","description":"mid","governance":{"ownerTeam":"team-mid"}},
    {"sequenceId":"z-high","outputMatches":[1,1],"ragStatusCode":"RED",
     "processStatus":"error","description":"high","governance":{"ownerTeam":"team-high"}}
  ]})");

  PerceptualSpaceRuntime sim(32);
  sim.add_machine(m);
  auto step = sim.process_immediate(fire_at(32));

  // One operation for the machine, carrying all three contributors.
  assert(step.mergeBatch.size() == 1);
  const auto& op = step.mergeBatch[0];
  assert((op.sequenceIds == std::vector<std::string>{"a-low", "m-mid", "z-high"}));
  // "or" over [1,0], [0,1] and [1,1].
  assert((op.values == Vector{1.0, 1.0}));

  assert(op.governance.has_value());
  assert(op.governance->ragStatusCode == "RED");
  // WHOLE, not composed. A record with z-high's ragStatusCode and a-low's
  // ownerTeam describes no rule that exists, and it is a real on-call rota that
  // reads ownerTeam.
  assert(op.governance->sequenceId    == "z-high");
  assert(op.governance->processStatus == "error");
  assert(op.governance->description   == "high");
  assert(op.governance->ownerTeam     == "team-high");

  // Tie — two contributors at the same rank. Broken by the lexicographically
  // smallest sequenceId so the answer cannot depend on enumeration order, which
  // is what differs between runtimes.
  Machine tie = make_multi_sequence_machine("machine-tie", {
      {"a-red", Vector{1.0, 0.0}},
      {"z-red", Vector{0.0, 1.0}},
  }, 20, 2);
  tie.metadata["triggerConfig"] = json::parse(R"({"rules":[
    {"sequenceId":"a-red","outputMatches":[1,0],"ragStatusCode":"RED",
     "processStatus":"error","description":"first-red"},
    {"sequenceId":"z-red","outputMatches":[0,1],"ragStatusCode":"RED",
     "processStatus":"error","description":"second-red"}
  ]})");

  PerceptualSpaceRuntime tieSim(32);
  tieSim.add_machine(tie);
  auto tieStep = tieSim.process_immediate(fire_at(32));
  assert(tieStep.mergeBatch.size() == 1);
  const auto& tieOp = tieStep.mergeBatch[0];
  assert((tieOp.sequenceIds == std::vector<std::string>{"a-red", "z-red"}));
  assert(tieOp.governance.has_value());
  assert(tieOp.governance->sequenceId  == "a-red");
  assert(tieOp.governance->description == "first-red");

  // No contributor resolving means no decision — not an empty one.
  Machine bare = make_multi_sequence_machine("machine-bare", {{"only", Vector{1.0, 0.0}}}, 20, 2);
  PerceptualSpaceRuntime bareSim(32);
  bareSim.add_machine(bare);
  auto bareStep = bareSim.process_immediate(fire_at(32));
  assert(bareStep.mergeBatch.size() == 1);
  assert(!bareStep.mergeBatch[0].governance.has_value());
}

// The event bus keys subscriptions on machineId + "|" + sequenceId and writes
// into the perceptual space. A folded operation has no single sequenceId, so an
// implementation that reads one scalar either matches nothing — meta machines
// never fire — or matches one arbitrarily chosen member. Every contributing
// sequence must still fire its subscriptions (FOLD_PLACEMENT.md 5).
static void verify_event_bus_fires_for_every_contributor() {
  Machine producer = make_multi_sequence_machine("machine-producer", {
      {"seq-alpha", Vector{1.0, 0.0}},
      {"seq-beta",  Vector{0.0, 1.0}},
  }, 20, 2);

  // A subscriber with no sequences of its own: it exists to declare the two
  // subscriptions and to be somewhere for the latched bits to land.
  PerceptualMapping subMapping{{30, 2}, {40, 2}};
  Machine subscriber("Subscriber", "event bus test", ArbiterRule::Passthrough, subMapping,
                     "machine-subscriber");
  subscriber.metadata["compose"] = json::parse(R"({"subscriptions":[
    {"producerMachineId":"machine-producer","producerSequenceId":"seq-alpha","bitOffset":30},
    {"producerMachineId":"machine-producer","producerSequenceId":"seq-beta", "bitOffset":31}
  ]})");

  PerceptualSpaceRuntime sim(64);
  sim.add_machine(producer);
  sim.add_machine(subscriber);
  auto step = sim.process_immediate(fire_at(64));

  // One merge operation, two contributors, two event-bus writes.
  assert(step.mergeBatch.size() == 1);
  assert(step.mergeBatch[0].sequenceIds.size() == 2);
  assert(step.eventBus.size() == 2);
  assert(step.eventBus[0].producerSequenceId == "seq-alpha");
  assert(step.eventBus[0].bitOffset == 30);
  assert(step.eventBus[1].producerSequenceId == "seq-beta");
  assert(step.eventBus[1].bitOffset == 31);
  // The writes reached the space — this is the consumer whose behaviour has to
  // be identical rather than analogous.
  assert(step.perceptualSpace[30] == 1.0);
  assert(step.perceptualSpace[31] == 1.0);
}

// A refusal is the machine presenting NOTHING, and nothing is not zeros. The
// Łukasiewicz pair is undefined without a declared chain top and refuses rather
// than guessing one; the machine then contributes no operation for the region,
// exactly as if it had completed no Reality Event (FOLD_PLACEMENT.md 2).
// Contributing a zero vector instead would have the arbiter resolve — and the
// PE clear — a region no machine wrote.
static void verify_fold_refusal_contributes_nothing() {
  Machine m = make_multi_sequence_machine("machine-refuse", {
      {"a-seq", Vector{1.0, 0.0}},
      {"b-seq", Vector{0.0, 1.0}},
  }, 20, 2);
  // No outputAlphabetTop declared. No corpus machine declares one either — the
  // two that select a chain fold both select "join", which needs no top — so
  // the refusal path is reachable only by a machine that asks for the
  // Łukasiewicz pair without saying what its chain is.
  m.outputMergeTransformation = OutputMergeTransformation::StrongDisjunction;

  PerceptualSpaceRuntime sim(32);
  sim.add_machine(m);
  auto step = sim.process_immediate(fire_at(32));

  assert(step.mergeBatch.empty());
  const auto& msr = step.machineResults.at("machine-refuse");
  assert(!msr.mergedOutputVector.has_value());
  // The sequences DID complete Reality Events — the arbiter's pick is still
  // reported — but the machine presents nothing, so nothing is written.
  assert(msr.outputVector.has_value());
  assert(step.perceptualSpace[20] == 0.0);
  assert(step.perceptualSpace[21] == 0.0);

  // Declaring the chain top makes the same machine contribute normally, which
  // is what confirms the refusal was about k and not about the machine. The top
  // lives on the perceptual mapping, where machine.schema.json puts it.
  m.perceptualMapping->outputAlphabetTop = 1;
  PerceptualSpaceRuntime declared(32);
  declared.add_machine(m);
  auto ok = declared.process_immediate(fire_at(32));
  assert(ok.mergeBatch.size() == 1);
  assert((ok.mergeBatch[0].values == Vector{1.0, 1.0}));
  assert((ok.mergeBatch[0].sequenceIds == std::vector<std::string>{"a-seq", "b-seq"}));
}

// A refusal withdraws the machine's VALUE, not its firings.
//
// §2 says a refusing fold contributes no MergeOperation; §5 says every
// (producer machine, producer sequence) subscription that would have fired must
// still fire. Both hold only if the event bus is driven by which CESs
// completed rather than by mergeBatch — read off the batch, a refusal silently
// retracts the producer's firings and its meta machines never see it fire.
static void verify_refusal_still_fires_the_event_bus() {
  Machine producer = make_multi_sequence_machine("machine-refuse-bus", {
      {"seq-alpha", Vector{1.0, 0.0}},
      {"seq-beta",  Vector{0.0, 1.0}},
  }, 20, 2);
  // Refuses: the Łukasiewicz pair with no declared chain top.
  producer.outputMergeTransformation = OutputMergeTransformation::StrongConjunction;

  PerceptualMapping subMapping{{30, 2}, {40, 2}};
  Machine subscriber("Subscriber", "refusal event bus test", ArbiterRule::Passthrough, subMapping,
                     "machine-refuse-sub");
  subscriber.metadata["compose"] = json::parse(R"({"subscriptions":[
    {"producerMachineId":"machine-refuse-bus","producerSequenceId":"seq-alpha","bitOffset":30},
    {"producerMachineId":"machine-refuse-bus","producerSequenceId":"seq-beta", "bitOffset":31}
  ]})");

  PerceptualSpaceRuntime sim(64);
  sim.add_machine(producer);
  sim.add_machine(subscriber);
  auto step = sim.process_immediate(fire_at(64));

  // No value presented — nothing reaches arbitration, and the output region is
  // untouched.
  assert(step.mergeBatch.empty());
  assert(!step.machineResults.at("machine-refuse-bus").mergedOutputVector.has_value());
  assert(step.perceptualSpace[20] == 0.0);
  assert(step.perceptualSpace[21] == 0.0);

  // But both Reality Events completed, so both subscriptions fire and both bits
  // latch. This is the assertion that fails if the bus is read off mergeBatch.
  assert(step.eventBus.size() == 2);
  assert(step.eventBus[0].producerSequenceId == "seq-alpha");
  assert(step.eventBus[1].producerSequenceId == "seq-beta");
  assert(step.perceptualSpace[30] == 1.0);
  assert(step.perceptualSpace[31] == 1.0);
}

// ── PE reset: validate activity, never assign it ─────────────────────────────
//
// RealityEngine_CPP#41. The rules, which must match the other three PE
// runtimes byte for byte on the reported `active` flag:
//
//   sensor    — active iff holding a value inside its TTL
//   test      — active iff its interned sequence is non-empty, rewound to 0
//   simulated — active; it generates from the zeroed globalStep
//
// The acceptance case in the issue is the first one below: register a sensor,
// feed a value with a short TTL, wait out the TTL, reset, and the source must
// report inactive.

static SourceConfig make_sensor(const std::string& id, const std::string& sensorId,
                                RegionMapping region, long ttlMs) {
  SourceConfig s;
  s.kind = "sensor";
  s.id = id;
  s.name = id;
  s.sensorId = sensorId;
  s.region = region;
  s.ttlMs = ttlMs;
  s.active = true;
  return s;
}

static void verify_reset_validates_sensor_activity() {
  PerceptionEngine pe;

  // Fed, then expired. The assembled vector was always right — an expired
  // sensor contributes zeros at assembly — but the reported flag stayed true.
  pe.add_source(make_sensor("sensor-expired", "sensor.expired", {8, 2}, /*ttlMs=*/25));
  // Fed, still inside a generous TTL.
  pe.add_source(make_sensor("sensor-live", "sensor.live", {12, 2}, /*ttlMs=*/60000));
  // Registered but never fed. Declared, inactive, waiting for its first value.
  pe.add_source(make_sensor("sensor-silent", "sensor.silent", {16, 2}, /*ttlMs=*/60000));

  assert(pe.update_sensor_value("sensor.expired", {1.0, 0.0}));
  assert(pe.update_sensor_value("sensor.live", {0.5, 0.25}));

  // Wait the short TTL out. 25ms with a 60ms sleep leaves ample margin under a
  // loaded scheduler without making the suite slow.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));

  pe.reset();

  auto expired = pe.get_source("sensor-expired");
  assert(expired.has_value());
  assert(!expired->active);
  // Reset rewinds the run; it does not discard what an integration fed in.
  // Clearing these would erase the evidence the flag was computed from and
  // would lose a reading whose TTL had not in fact expired.
  assert(expired->lastValue == Vector({1.0, 0.0}));
  assert(expired->lastUpdated.has_value());

  auto live = pe.get_source("sensor-live");
  assert(live.has_value());
  assert(live->active);
  assert(live->lastValue == Vector({0.5, 0.25}));

  auto silent = pe.get_source("sensor-silent");
  assert(silent.has_value());
  assert(!silent->active);
  assert(!silent->lastUpdated.has_value());

  // The reported state and the assembled contribution now agree: the expired
  // sensor is absent from both.
  Vector assembled = pe.assemble_vector();
  assert(assembled[8] == 0.0 && assembled[9] == 0.0);
  assert(assembled[12] == 0.5 && assembled[13] == 0.25);
}

static void verify_reset_validates_test_and_simulated_activity() {
  PerceptionEngine pe;

  SourceConfig played;
  played.kind = "test";
  played.id = "test-played-out";
  played.name = "played out";
  played.region = {20, 2};
  played.inputs = {{1.0, 0.0}};
  played.loop = false;
  played.active = true;
  pe.add_source(played);

  SourceConfig empty;
  empty.kind = "test";
  empty.id = "test-empty";
  empty.name = "no interned sequence";
  empty.region = {24, 2};
  empty.active = true;
  pe.add_source(empty);

  // Explicitly paused before the reset. An operator-deactivated source is run
  // state, not configuration, so the reset clears the pause and the rules alone
  // decide the flag — no "preserve if manually deactivated" carry-forward.
  SourceConfig sim;
  sim.kind = "simulated";
  sim.id = "sim-1";
  sim.name = "simulated";
  sim.region = {28, 2};
  sim.pattern = SimPattern::Sine;
  sim.active = false;
  pe.add_source(sim);

  SourceConfig paused;
  paused.kind = "test";
  paused.id = "test-paused";
  paused.name = "paused by operator";
  paused.region = {44, 2};
  paused.inputs = {{0.0, 1.0}};
  paused.active = false;
  pe.add_source(paused);

  // Run the non-looping test source off the end of its sequence — advance()
  // deactivates it there — and move globalStep off zero.
  pe.advance();
  assert(!pe.get_source("test-played-out")->active);
  assert(pe.globalStep == 1);

  pe.reset();

  assert(pe.globalStep == 0);
  // Rewound to step 0 with a vector to supply there, so it is live again and
  // replays from the top.
  assert(pe.get_source("test-played-out")->active);
  assert(pe.assemble_vector()[20] == 1.0);
  // A test source with nothing interned supplies nothing. Reporting it active
  // would be assignment, which is the behaviour the contract replaces.
  assert(!pe.get_source("test-empty")->active);
  // A simulated source always has a value to generate from the zeroed step —
  // including one that was explicitly paused before the reset.
  assert(pe.get_source("sim-1")->active);
  // Same for a paused test source that still has a sequence to replay.
  assert(pe.get_source("test-paused")->active);
}

static void verify_reset_is_membership_neutral() {
  PerceptionEngine pe;
  pe.add_source(make_sensor("sensor-kept", "sensor.kept", {32, 2}, /*ttlMs=*/60000));
  SourceConfig t;
  t.kind = "test";
  t.id = "test-kept";
  t.name = "kept";
  t.region = {36, 2};
  t.inputs = {{1.0, 1.0}};
  pe.add_source(t);

  const size_t before = pe.get_sources().size();
  pe.reset();
  // Reset never manufactures or drops a source (RealityEngine_CI#163 point 4).
  assert(pe.get_sources().size() == before);
  assert(pe.get_source("sensor-kept").has_value());
  assert(pe.get_source("test-kept").has_value());
}

static void verify_only_ingress_originates_sensor_activity() {
  // An integration source's active state is always traceable to an ingress
  // event and expires with that value's TTL. Registration declares the source
  // inactive no matter what flag it asks for, so no registration path can
  // advertise a sensor that has never reported.
  PerceptionEngine pe;

  SourceConfig declared = make_sensor("sensor-declared", "sensor.declared", {60, 2}, /*ttlMs=*/60000);
  assert(declared.active);  // the caller asked for active
  auto added = pe.add_source(declared);
  assert(!added.active);
  assert(!pe.get_source("sensor-declared")->active);

  // Every observation point agrees, through register and reset.
  pe.reset();
  assert(!pe.get_source("sensor-declared")->active);
  // And it is still declared — inactive is not absent.
  assert(pe.get_source("sensor-declared").has_value());

  // A path that constructs the source while delivering a value still comes out
  // active, because the value is in hand before add_source sees it. This is the
  // MQTT auto-provision and signal-ingest shape.
  SourceConfig provisioned = make_sensor("sensor-provisioned", "sensor.provisioned", {64, 2}, /*ttlMs=*/60000);
  provisioned.lastValue = {1.0, 0.5};
  provisioned.lastUpdated = now_ms();
  assert(pe.add_source(provisioned).active);

  // A stale value does not confer activity either — it expires with its TTL.
  SourceConfig stale = make_sensor("sensor-stale", "sensor.stale", {68, 2}, /*ttlMs=*/10);
  stale.lastValue = {1.0, 1.0};
  stale.lastUpdated = now_ms() - 5000;
  assert(!pe.add_source(stale).active);
}

static void verify_sensor_can_be_paused() {
  // The asymmetry (#43). add_source derives a sensor's flag from value liveness
  // and ignores the flag the caller asked for, which is correct for activation
  // — see verify_ingress_invariant above. Applied to deactivation too, it left
  // a live sensor with no way to be paused: PATCH /api/sources/:id round-trips
  // through add_source, so `{"active": false}` returned 200 and changed nothing.
  //
  // Activation is earned; deactivation is not. Only one direction needs the
  // invariant.
  PerceptionEngine pe;
  pe.add_source(make_sensor("sensor-pausable", "sensor.pausable", {72, 2}, /*ttlMs=*/60000));
  assert(pe.update_sensor_value("sensor.pausable", {1.0, 0.5}));
  assert(pe.get_source("sensor-pausable")->active);

  assert(pe.deactivate_source("sensor-pausable"));
  assert(!pe.get_source("sensor-pausable")->active);

  // Pausing asserts nothing about ingress, so the value and its TTL survive.
  // The source is still declared, still holds what it last reported, and is
  // simply not contributing.
  auto paused = pe.get_source("sensor-pausable");
  assert(paused.has_value());
  assert(paused->lastValue.size() == 2);
  Vector assembled = pe.assemble_vector();
  assert(assembled[72] == 0.0);
  assert(assembled[73] == 0.0);

  // A pause is a stored-flag decision and reset recomputes from rules alone, so
  // it does not survive one. `reported = stored AND validated` and the value is
  // still live, so reset re-validates it back to active. That is the settled
  // contract (RealityEngine_CI#163 point 3): reset validates activity, never
  // assigns it, and does not preserve an explicit pause.
  pe.reset();
  assert(pe.get_source("sensor-pausable")->active);

  // The next value re-earns activity through the ordinary ingress path.
  assert(pe.deactivate_source("sensor-pausable"));
  assert(!pe.get_source("sensor-pausable")->active);
  assert(pe.update_sensor_value("sensor.pausable", {0.25, 0.75}));
  assert(pe.get_source("sensor-pausable")->active);

  // Unknown ids are reported, not silently accepted.
  assert(!pe.deactivate_source("sensor-not-here"));
}

static void verify_sensor_value_earns_activity() {
  // The other half of validating activity: once reset correctly reports an
  // expired sensor inactive, a later reading has to bring it back. Activity is
  // earned by the first value (RealityEngine_CI#163 point 2b), and every sensor
  // ingress in the PE server funnels through update_sensor_value, so that is
  // where it is earned. Without this a reset sensor would be skipped by
  // assemble_vector() forever — a worse defect than the reported-state one.
  PerceptionEngine pe;
  pe.add_source(make_sensor("sensor-revived", "sensor.revived", {40, 2}, /*ttlMs=*/25));
  assert(pe.update_sensor_value("sensor.revived", {1.0, 1.0}));
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  pe.reset();
  assert(!pe.get_source("sensor-revived")->active);

  assert(pe.update_sensor_value("sensor.revived", {0.75, 0.25}));
  assert(pe.get_source("sensor-revived")->active);
  Vector assembled = pe.assemble_vector();
  assert(assembled[40] == 0.75);
  assert(assembled[41] == 0.25);
}

// ── two sources on one cell: the incumbent writer keeps it ───────────────────
//
// ARBITER_CONTRACT.md §4.4b (owner decision, 2026-10-02). Two sources writing a
// cell in one transition violates the single transition time constraint. Within
// a tier the source activated earliest keeps the cell; equal activation
// instants — every seed interned at boot — fall back to canonical (name, id),
// first in order winning. Before this the *last* name won.
static SourceConfig make_seed(const std::string& id, const std::string& name,
                              RegionMapping region, Vector values) {
  SourceConfig s;
  s.kind = "test";
  s.id = id;
  s.name = name;
  s.region = region;
  s.inputs = {std::move(values)};
  s.loop = true;
  return s;
}

static const ContendedCell* contended_cell(const std::vector<ContendedCell>& cells, int cell) {
  for (const auto& c : cells) if (c.cell == cell) return &c;
  return nullptr;
}

static void verify_stt_incumbent_source() {
  // Same instant (boot): canonical (name, id), first wins — not last.
  {
    PerceptionEngine pe;
    pe.add_source(make_seed("seed-b", "Beta seed", {10, 2}, {0.25, 0.25}));
    pe.add_source(make_seed("seed-a", "Alpha seed", {10, 2}, {0.75, 0.75}));
    assert(pe.assemble_vector()[10] == 0.75);
    auto cells = pe.source_contention();
    assert(cells.size() == 2);
    const ContendedCell* c = contended_cell(cells, 10);
    assert(c && c->resolution == "incumbent" && c->winner.id == "seed-a");
    assert(c->suppressed.size() == 1 && c->suppressed[0].id == "seed-b");
  }
  // A newcomer loses, however its name sorts.
  {
    PerceptionEngine pe;
    pe.add_source(make_seed("seed-m", "Middle seed", {20, 1}, {0.5}));
    pe.advance();  // transition 1
    pe.add_source(make_seed("seed-z", "Aardvark seed", {20, 1}, {1.0}));
    assert(pe.get_source("seed-m")->activatedAt == 0);
    assert(pe.get_source("seed-z")->activatedAt == 1);
    assert(pe.assemble_vector()[20] == 0.5);
    // Giving up the cell and coming back makes the old incumbent the newcomer.
    assert(pe.deactivate_source("seed-m"));
    pe.advance();  // transition 2
    auto patched = *pe.get_source("seed-m");
    patched.active = true;
    pe.add_source(patched);
    assert(pe.get_source("seed-m")->activatedAt == 2);
    assert(pe.assemble_vector()[20] == 1.0);
    // A patch of a source that stays active keeps its claim.
    auto kept = *pe.get_source("seed-z");
    kept.name = "Renamed aardvark";
    pe.add_source(kept);
    assert(pe.get_source("seed-z")->activatedAt == 1);
  }
  // Live over seed is the tier, recorded as such; live vs live is incumbency.
  {
    PerceptionEngine pe;
    pe.add_source(make_seed("seed-hk", "Zz HealthKit seed", {30, 1}, {1.0}));
    pe.advance();  // transition 1
    pe.add_source(make_sensor("live-early", "hk.early", {30, 1}, /*ttlMs=*/60000));
    assert(pe.update_sensor_value("hk.early", {0.25}));
    pe.advance();  // transition 2
    pe.add_source(make_sensor("live-late", "hk.late", {30, 1}, /*ttlMs=*/60000));
    assert(pe.update_sensor_value("hk.late", {0.75}));
    assert(pe.get_source("live-early")->activatedAt == 1);
    assert(pe.get_source("live-late")->activatedAt == 2);
    assert(pe.assemble_vector()[30] == 0.25);
    const auto cells = pe.source_contention();
    const ContendedCell* c = contended_cell(cells, 30);
    assert(c && c->resolution == "incumbent" && c->winner.id == "live-early");
    assert(c->suppressed.size() == 2);
    // Only the seed contending is the tier deciding.
    assert(pe.deactivate_source("live-late"));
    const auto tier = pe.source_contention();
    const ContendedCell* t = contended_cell(tier, 30);
    assert(t && t->resolution == "live-over-seed" && t->winner.id == "live-early");
  }
  // Counting is the push's job: source_contention is pure; record_contention
  // counts; reset clears and re-stamps every source to instant 0.
  {
    PerceptionEngine pe;
    pe.add_source(make_seed("seed-a", "Alpha seed", {40, 1}, {1.0}));
    pe.advance();
    pe.add_source(make_seed("seed-b", "Beta seed", {40, 1}, {0.5}));
    (void)pe.source_contention();
    assert(pe.contention_json().at("counters").array().empty());
    pe.record_contention();
    pe.record_contention();
    const Json j = pe.contention_json();
    assert(j.at("cells").array().size() == 1);
    const auto& counters = j.at("counters").array();
    assert(counters.size() == 2);
    assert(counters[0].at("id").as_string() == "seed-a" && counters[0].at("contended").as_number() == 2 &&
           counters[0].at("suppressed").as_number() == 0);
    assert(counters[1].at("id").as_string() == "seed-b" && counters[1].at("suppressed").as_number() == 2);
    pe.reset();
    assert(pe.get_source("seed-b")->activatedAt == 0);
    assert(pe.contention_json().at("counters").array().empty());
    assert(pe.contention_json().at("cells").array().empty());
    // Removing a source drops its counters.
    pe.record_contention();
    assert(pe.remove_source("seed-b"));
    assert(pe.contention_json().at("counters").array().size() == 1);
  }
}

// ── a source on an OSRE cell is folded with the OSRE value ───────────────────
//
// ARBITER_CONTRACT.md §4.4b: the writing machine's declared
// outputMergeTransformation, over [0..1], resolves a source against the OSRE
// term. Before, the source simply replaced it.
static bool near(double a, double b) { return std::abs(a - b) < 1e-12; }

static void verify_osre_fold_operator() {
  assert(near(fold_unit_interval("or", 0.3, 0.6), 0.6));
  assert(near(fold_unit_interval("join", 0.3, 0.6), 0.6));
  assert(near(fold_unit_interval("and", 0.3, 0.6), 0.3));
  assert(near(fold_unit_interval("meet", 0.3, 0.6), 0.3));
  assert(near(fold_unit_interval("discrete-median", 0.3, 0.6), 0.3));
  assert(near(fold_unit_interval("strong-disjunction", 0.7, 0.6), 1.0));
  assert(near(fold_unit_interval("strong-conjunction", 0.7, 0.6), 0.3));
  assert(near(fold_unit_interval("strong-conjunction", 0.2, 0.3), 0.0));
  assert(near(fold_unit_interval("xor", 0.25, 1.0), 0.75));
  assert(near(fold_unit_interval("nor", 0.25, 0.5), 0.5));
  assert(near(fold_unit_interval("nand", 0.25, 0.5), 0.75));
  assert(near(fold_unit_interval("not-a-name", 0.25, 0.5), 0.5));

  PerceptionEngine pe(64);
  Vector ps(64, 0.0);
  ps[50] = 0.6;
  ps[51] = 0.6;
  ps[52] = 0.6;  // OSRE-only: no source writes it
  pe.update_from_perceptual_space(ps);
  pe.add_source(make_seed("seed-osre", "OSRE lane seed", {50, 2}, {0.3, 0.3}));
  // Without an OSRE term the source's value stands, as before.
  assert(near(pe.assemble_vector()[50], 0.3));
  pe.set_osre_fold_ops({{50, "or"}, {51, "and"}, {52, "or"}});
  Vector v = pe.assemble_vector();
  assert(near(v[50], 0.6));  // max(0.3, 0.6)
  assert(near(v[51], 0.3));  // min(0.3, 0.6)
  assert(near(v[52], 0.6));  // OSRE only — unchanged
  pe.set_osre_fold_ops({{50, "strong-disjunction"}});
  assert(near(pe.assemble_vector()[50], 0.9));
  pe.reset();
  // Reset clears the fold along with the OSRE term it folded with.
  assert(near(pe.assemble_vector()[50], 0.3));
}

// The fold on a declared cell (ARBITER_CONTRACT.md §4.4b, amended 2026-10-04,
// RealityEngine_CI#525): the arbitration registry's rule governs, so under
// PRECEDENCE {acp:1, machine:3} a machine at 0 beats an agent at 1 -- the one
// pair where T_M ('or' = max) would let the generated value win. Every fold is
// recorded and counted; undeclared cells keep T_M. Cells 9050-9052, which no
// other test declares: the registry is a process singleton and load() adds.
static void verify_fold_declared_rule() {
  auto near = [](double a, double b) { return std::fabs(a - b) < 1e-12; };
  auto src = [](const std::string& origin, const std::string& kind) {
    SourceConfig s;
    s.origin = origin;
    s.kind = kind;
    return s;
  };
  assert(source_provider(src("acp.openclaw.target.assessment", "sensor")) == "acp");
  assert(source_provider(src("openclaw", "sensor")) == "acp");
  assert(source_provider(src("ollama", "sensor")) == "localai");
  assert(source_provider(src("localai.x-mcp-y", "sensor")) == "localai");  // first segment, never a substring
  assert(source_provider(src("mqtt", "sensor")) == "mqtt");
  assert(source_provider(src("", "sensor")) == "sensor");
  assert(source_provider(src("signal", "test")) == "synthetic");
  assert(determinism_of(source_provider(src("somesurface.x", "sensor"))) == Determinism::Generated);

  const std::string path = "/tmp/re-cpp-fold-registry.json";
  std::ofstream(path) << R"({"entries":[
    {"cell":9050,"rule":"PRECEDENCE","providerRanks":{"acp":1,"machine":3}},
    {"cell":9052,"rule":"PRECEDENCE","providerRanks":{"acp":3,"machine":3}},
    {"cell":9053,"rule":"PRECEDENCE","providerRanks":{"acp":1,"machine":3}}]})";
  setenv("ARBITRATION_REGISTRY", path.c_str(), 1);
  ArbitrationRegistry::instance().load("");
  unsetenv("ARBITRATION_REGISTRY");

  PerceptionEngine pe(9100);
  Vector ps(9100, 0.0);
  ps[9051] = 0.2;  // the machine wrote 0 at 9050 and 9052, 0.2 at 9051
  pe.update_from_perceptual_space(ps);
  SourceConfig agent = make_seed("agent", "agent assessment", {9050, 3}, {1.0, 1.0, 1.0});
  agent.origin = "acp.openclaw.target.assessment";
  pe.add_source(agent);
  // A seed the cell does not name, on declared cell 9053: it keeps T_M.
  pe.add_source(make_seed("seed", "unnamed seed", {9053, 1}, {1.0}));
  pe.set_osre_fold(std::map<int, OsreFoldCell>{
      {9050, {"Peer", "or"}}, {9051, {"Peer", "or"}}, {9052, {"Peer", "or"}}, {9053, {"Peer", "or"}}});
  std::vector<FoldRecord> folds;
  Vector v = pe.assemble_vector(&folds);
  assert(near(v[9050], 0.0));  // PRECEDENCE: the machine's 0 beats the agent's 1 (5a)
  assert(near(v[9051], 1.0));  // undeclared: T_M = max(1, 0.2)
  assert(near(v[9052], 1.0));  // equal ranks fall back to T_M
  assert(near(v[9053], 1.0));  // an unnamed provider keeps T_M on a declared cell
  assert(folds.size() == 4 && folds[0].cell == 9050 && folds[1].cell == 9051 && folds[2].cell == 9052);
  assert(folds[3].cell == 9053 && folds[3].review == "provider-unranked" && folds[3].provider == "synthetic");
  assert(folds[0].resolution == "declared-rule" && folds[0].rule == "PRECEDENCE" && folds[0].kept == "osre");
  assert(folds[0].provider == "acp" && folds[0].machine == "Peer");
  assert(folds[1].resolution == "osre-fold" && folds[1].op == "or" && folds[1].kept == "source");
  assert(folds[2].resolution == "osre-fold" && folds[2].declaredRule == "PRECEDENCE");

  pe.record_contention();
  Json c = pe.contention_json();
  assert(c.at("folds").array().size() == 4);
  const Json& counter = c.at("counters").array().front();
  assert(counter.at("contended").as_number() == 1 && counter.at("suppressed").as_number() == 1);
  pe.assemble_vector();  // a read assembles, but never records or counts
  assert(pe.contention_json().at("counters").array().front().at("contended").as_number() == 1);
  pe.reset();
  assert(pe.contention_json().at("folds").array().empty());
  std::remove(path.c_str());
}

// ── activity expires continuously, not at reset ──────────────────────────────
//
// RealityEngine_CI#175. #41 made reset() validate the stored flag; this makes
// every read report the validated value:
//
//     reported_active = stored_active AND validated_active(kind)
//
// with validated_active the same per-kind predicate reset applies. A sensor's
// TTL can lapse at any point between two resets, and the reported flag has to
// lapse with it rather than wait for a reset to notice.
//
// Both conjuncts are checked below, because dropping either one is a live
// failure mode: without stored_active a paused source would be resurrected by
// validation; without validated_active a stale flag would still read live.

// One source, serialized against a caller-supplied instant. Everything the rule
// depends on is in the struct, so the whole conjunction can be exercised
// without touching the wall clock — no sleeps, no margins, no flake.
static bool serialized_active_at(const SourceConfig& s, long long now) {
  return to_json(s, now).at("active").as_bool();
}

static void verify_serialization_reports_stored_and_validated() {
  // A sensor fed at t=1000 with a 500ms TTL. Live through t=1500, stale after.
  SourceConfig sensor = make_sensor("sensor-clocked", "sensor.clocked", {80, 2}, /*ttlMs=*/500);
  sensor.lastValue = {1.0, 1.0};
  sensor.lastUpdated = 1000;
  sensor.active = true;

  assert(serialized_active_at(sensor, 1200));
  assert(serialized_active_at(sensor, 1500));   // the boundary is inside the window
  assert(!serialized_active_at(sensor, 1501));  // ...and one tick past it is not
  assert(!serialized_active_at(sensor, 9000));

  // Serialization is a read. Reporting the source inactive must not write that
  // back — otherwise asking what the sources are would change what they are,
  // and the next reading would land on a source someone else had deactivated.
  assert(sensor.active);
  assert(sensor.lastUpdated == 1000);
  assert(sensor.lastValue == Vector({1.0, 1.0}));

  // stored_active is the other conjunct: an explicitly paused sensor reads
  // inactive even while its value is well inside the TTL. Validation can only
  // take activity away, never grant it.
  SourceConfig paused = sensor;
  paused.id = "sensor-paused";
  paused.active = false;
  assert(!serialized_active_at(paused, 1200));

  // The same invariant #41 established at every other observation point: a
  // sensor that has never been fed cannot be talked into activity by a
  // validation pass, whatever the stored flag says.
  SourceConfig silent = make_sensor("sensor-unfed", "sensor.unfed", {84, 2}, /*ttlMs=*/60000);
  silent.active = true;
  assert(!serialized_active_at(silent, 1200));

  // test — validated on having an interned sequence to supply from.
  SourceConfig withInputs;
  withInputs.kind = "test";
  withInputs.id = "test-serialized";
  withInputs.name = "test-serialized";
  withInputs.region = {88, 2};
  withInputs.inputs = {{1.0, 0.0}};
  withInputs.active = true;
  assert(serialized_active_at(withInputs, 1200));

  SourceConfig emptyInputs = withInputs;
  emptyInputs.id = "test-serialized-empty";
  emptyInputs.inputs.clear();
  assert(!serialized_active_at(emptyInputs, 1200));

  SourceConfig pausedTest = withInputs;
  pausedTest.id = "test-serialized-paused";
  pausedTest.active = false;
  assert(!serialized_active_at(pausedTest, 1200));

  // simulated — always has a value to generate, so the stored flag alone
  // decides.
  SourceConfig sim;
  sim.kind = "simulated";
  sim.id = "sim-serialized";
  sim.name = "sim-serialized";
  sim.region = {92, 2};
  sim.pattern = SimPattern::Sine;
  sim.active = true;
  assert(serialized_active_at(sim, 9000));
  sim.active = false;
  assert(!serialized_active_at(sim, 9000));
}

static Json find_serialized_source(const Json& state, const std::string& id) {
  for (const auto& s : state.at("sources").array())
    if (s.at("id").as_string() == id) return s;
  assert(false && "source missing from the serialized state");
  return Json(nullptr);
}

static void verify_state_reports_expiry_without_a_reset() {
  // The case the issue is about: nothing resets, and the TTL lapses anyway.
  // Under the old behaviour the stale sensor kept reporting active until the
  // next reset happened to recompute it.
  PerceptionEngine pe;
  pe.add_source(make_sensor("sensor-lapsing", "sensor.lapsing", {96, 2}, /*ttlMs=*/25));
  pe.add_source(make_sensor("sensor-holding", "sensor.holding", {100, 2}, /*ttlMs=*/60000));
  assert(pe.update_sensor_value("sensor.lapsing", {1.0, 0.0}));
  assert(pe.update_sensor_value("sensor.holding", {0.5, 0.25}));

  Json before = pe.state_json(Json(nullptr), false, 0);
  assert(find_serialized_source(before, "sensor-lapsing").at("active").as_bool());
  assert(find_serialized_source(before, "sensor-holding").at("active").as_bool());

  // 25ms TTL, 60ms sleep — ample margin under a loaded scheduler without making
  // the suite slow. No reset between the two reads.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));

  Json after = pe.state_json(Json(nullptr), false, 0);
  assert(!find_serialized_source(after, "sensor-lapsing").at("active").as_bool());
  // The fresh one is unaffected — expiry is per source, not a blanket sweep.
  assert(find_serialized_source(after, "sensor-holding").at("active").as_bool());

  // Reading did not write. The stored flag is still what ingress set, so the
  // last value is intact and a new reading revives the source directly.
  assert(pe.get_source("sensor-lapsing")->active);
  assert(pe.get_source("sensor-lapsing")->lastValue == Vector({1.0, 0.0}));
  assert(pe.update_sensor_value("sensor.lapsing", {0.75, 0.75}));
  Json revived = pe.state_json(Json(nullptr), false, 0);
  assert(find_serialized_source(revived, "sensor-lapsing").at("active").as_bool());

  // The reported flag and the assembled contribution agree throughout: the
  // sensor that read inactive was already contributing zeros.
  assert(pe.assemble_vector()[96] == 0.75);
}

static void verify_exhausted_test_source_serializes_inactive() {
  // A non-looping test source that has played out. advance() clears the stored
  // flag, and validated_active is true — its sequence is still interned — so
  // this only reads inactive because the reported value is a conjunction.
  // Validating alone, without the stored conjunct, would report it live again.
  PerceptionEngine pe;
  SourceConfig played;
  played.kind = "test";
  played.id = "test-exhausted";
  played.name = "test-exhausted";
  played.region = {104, 2};
  played.inputs = {{1.0, 0.0}};
  played.loop = false;
  played.active = true;
  pe.add_source(played);

  assert(find_serialized_source(pe.state_json(Json(nullptr), false, 0), "test-exhausted")
           .at("active").as_bool());

  pe.advance();  // steps off the end of a one-entry sequence

  Json exhausted = find_serialized_source(pe.state_json(Json(nullptr), false, 0), "test-exhausted");
  assert(!exhausted.at("active").as_bool());
  // Still declared, with its sequence intact — inactive is not absent, and a
  // reset can rewind it to the top and validate it live again.
  assert(exhausted.at("inputs").array().size() == 1);
  pe.reset();
  assert(find_serialized_source(pe.state_json(Json(nullptr), false, 0), "test-exhausted")
           .at("active").as_bool());
}

// The instance's Lamport clock (RealityEngine_CI#296). A UUID belongs to an
// instance, never an engine type; `lamport` never resets, and for an allocated
// instance it survives restarts through a reserved high-water mark. Two live
// processes may not present the same UUID.
static void verify_instance_clock() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
                       ("re-cpp-lamport-" + std::to_string(std::random_device{}()));
  const std::string uuid = "0192f3a0-0000-7000-8000-0000000002d9";
  const fs::path file = dir / (uuid + ".lamport");
  fs::path commitFile = file;
  commitFile.replace_extension(".commit");
  constexpr long long R = InstanceClock::kReservation;

  {
    auto minted = InstanceClock::minted();
    assert(InstanceClock::canonical_uuid(minted.instance()));
    assert(minted.instance()[14] == '7');                       // version 7
    assert(minted.lamport() == 0 && minted.commit() == 0);
    const auto first = minted.commit_step();
    assert(first.lamport == 1 && first.commit == 1);          // a commit ticks both
    assert(minted.send() == 2 && minted.commit() == 1);       // a send ticks lamport only
    assert(minted.receive(std::nullopt) == 3);                // a receive without a header: + 1
    assert(minted.receive(100) == 101);                       // max(local, received) + 1
    assert(minted.receive(5) == 102);                         // a received value behind moves it by one
    assert(minted.commit_step().commit == 2 && minted.lamport() == 103);  // lamport >= commit holds
    assert(InstanceClock::minted().instance() != minted.instance());  // one per participant
    assert(!InstanceClock::canonical_uuid("cpp-1"));             // an instance id is not a UUID
  }
  // The RE-Clock header (SURFACE_SPEC "The header").
  {
    assert(InstanceClock::parse_header("instance=" + uuid + "; lamport=42") == 42LL);
    assert(InstanceClock::parse_header("instance=" + uuid + ";lamport=0") == 0LL);
    assert(InstanceClock::parse_header("instance=" + uuid + " ;  lamport=9007199254740991") == 9007199254740991LL);
    for (const std::string& bad : std::vector<std::string>{std::string(""), std::string("lamport=1; instance=") + uuid,
                                  "instance=" + uuid, "instance=" + uuid + "; lamport=",
                                  "instance=" + uuid + "; lamport=-1", "instance=" + uuid + "; lamport=01",
                                  "instance=" + uuid + "; lamport=9007199254740992",
                                  "instance=" + uuid + "; lamport=1; x=2",
                                  "instance=0192F3A0-0000-7000-8000-0000000002D9; lamport=1",
                                  "instance=cpp-1; lamport=1",
                                  "instance=" + uuid + "; lamport=1, instance=" + uuid + "; lamport=2"}) {
      assert(!InstanceClock::parse_header(bad));
    }
    auto c = InstanceClock::minted();
    assert(c.header(7) == "instance=" + c.instance() + "; lamport=7");
    assert(InstanceClock::parse_header(c.header(7)) == 7LL);
  }
  long long last = 0;
  {
    auto first = InstanceClock::persisted(uuid, file);
    assert(first.commit_step().commit == 1 && first.commit_step().commit == 2);  // a new participant counts from 1
    assert(InstanceClock::read_reservation(file) == R && InstanceClock::read_reservation(commitFile) == R);
  }  // the lock is released with the clock
  {
    auto second = InstanceClock::persisted(uuid, file);
    const auto resumed = second.commit_step();
    assert(resumed.commit == R + 1 && resumed.lamport == R + 1);  // a restart never reissues a tick
    for (int i = 0; i < 1100; ++i) last = second.send();
    assert(InstanceClock::read_reservation(file) >= last);   // persisted before it was issued
    // A receive that jumps past the reservation is durable before it is used.
    const long long jumped = second.receive(last + 10 * R);
    assert(jumped == last + 10 * R + 1);
    assert(InstanceClock::read_reservation(file) >= jumped);
    last = jumped;
  }
  {
    auto third = InstanceClock::persisted(uuid, file);
    assert(third.send() > last);                             // and the next boot starts beyond it
    assert(third.commit() < third.lamport());                // the marks are kept apart
  }
  // A clock directory from before #600 holds only <uuid>.lamport, which counted
  // committed steps: it seeds both marks.
  {
    const std::string old = "0192f3a0-0000-7000-8000-0000000003aa";
    std::ofstream(dir / (old + ".lamport")) << "500\n";
    auto migrated = InstanceClock::persisted(old, dir / (old + ".lamport"));
    assert(migrated.commit() == 500 && migrated.lamport() == 500);
    assert(migrated.commit_step().commit == 501);
    fs::path oldCommit = dir / (old + ".commit");
    assert(InstanceClock::read_reservation(oldCommit) == 500 + R);
  }
  // A second live process with the same UUID refuses to boot. lockf locks are
  // per process, so the holder has to be another one.
  {
    int ready[2];
    assert(::pipe(ready) == 0);
    const pid_t child = ::fork();
    if (child == 0) {
      ::close(ready[0]);
      try {
        auto held = InstanceClock::persisted(uuid, file);
        char ok = 'y';
        (void)!::write(ready[1], &ok, 1);
        ::pause();
      } catch (...) {
      }
      ::_exit(0);
    }
    ::close(ready[1]);
    char signal = 0;
    assert(::read(ready[0], &signal, 1) == 1 && signal == 'y');
    bool refused = false;
    try {
      auto duplicate = InstanceClock::persisted(uuid, file);
    } catch (const std::runtime_error& e) {
      refused = std::string(e.what()).find("already live") != std::string::npos;
    }
    ::kill(child, SIGTERM);
    ::waitpid(child, nullptr, 0);
    ::close(ready[0]);
    assert(refused);
    auto afterExit = InstanceClock::persisted(uuid, file);  // released when the holder exits
    assert(afterExit.send() > last);
  }
  {
    std::ofstream(dir / "bad.lamport") << "not-a-number";
    bool refused = false;
    try {
      auto bad = InstanceClock::persisted(uuid, dir / "bad.lamport");
    } catch (const std::runtime_error&) {
      refused = true;
    }
    assert(refused);                                         // a corrupt clock refuses the boot
    refused = false;
    try {
      auto unwritable = InstanceClock::persisted(uuid, "/dev/null/cannot/x.lamport");
    } catch (const std::exception&) {
      refused = true;
    }
    assert(refused);                                         // so does an unwritable one
  }
  fs::remove_all(dir);
}

// ── cloneable machines (SURFACE_SPEC.md, "Cloneable machines") ───────────────
//
// Each rule of the nine-rule table, by the reason code a machine failing only
// that rule is given; the listing's shape and order; and the block space:
// lowest free first, a generation per block that recycling increments.
static Machine clone_fixture(const std::string& file, const std::string& metadata,
                             int inLen = 4, int outLen = 4, bool mapping = true) {
  const std::string pm = mapping
    ? R"("perceptualMapping": {"input": {"offset": 0, "length": )" + std::to_string(inLen) +
      R"(}, "output": {"offset": 100, "length": )" + std::to_string(outLen) + "}},"
    : "";
  const std::string raw = R"({"version": "1.0.0", "machine": {"name": ")" + file + R"(", )" + pm +
                          R"( "metadata": )" + metadata + R"(, "sequences": []}})";
  std::string stem = file.substr(0, file.size() - 5);
  Machine m = load_machine_from_json_string(raw, "machine-" + stem);
  m.sourceFile = file;
  return m;
}

static void verify_clone_space() {
  using namespace reality::clones;
  const std::string producer = R"({"type": "published-domain-bus-producer", "targetMachineFile": "Bus.json", "targetInputElements": [0, 1, 2]})";
  const std::string agent = R"("agentBinding": {"agent": "a"})";
  auto md = [&](const std::string& extra, const std::string& edges) {
    return "{" + agent + (extra.empty() ? "" : ", " + extra) + R"(, "interconnections": [)" + edges + "]}";
  };
  std::map<std::string, Machine> ms;
  auto put = [&](Machine m) { ms[m.id] = m; };
  put(clone_fixture("Ok.json", md("", producer)));
  put(clone_fixture("NoAgent.json", R"({"interconnections": [)" + producer + "]}"));
  put(clone_fixture("Handoff.json", R"({"interconnections": [{"type": "document-workflow-handoff", "sourceMachine": "Handoff"}]})"));
  put(clone_fixture("HandoffElsewhere.json", R"({"interconnections": [{"type": "document-workflow-handoff", "sourceMachine": "Other"}]})"));
  put(clone_fixture("NoFanout.json", md("", "")));
  put(clone_fixture("Bus.json", md("", producer)));
  put(clone_fixture("Safety.json", md(R"("severity": "life-safety")", producer)));
  put(clone_fixture("Fixture.json", md(R"("tags": ["x", "test-fixture"])", producer)));
  put(clone_fixture("Out.json", md(R"("cloneable": false)", producer)));
  put(clone_fixture("WideIn.json", md("", producer), 17, 4));
  put(clone_fixture("WideOut.json", md("", producer), 16, 17));
  put(clone_fixture("NoMapping.json", md("", producer), 0, 0, false));
  std::string wide;
  for (int i = 0; i < 6; ++i) wide += std::string(i ? ", " : "") + producer;  // 18 folded cells
  put(clone_fixture("WideFan.json", md("", wide)));

  const auto targets = bus_target_files(ms);
  assert(targets == std::set<std::string>{"Bus.json"});
  auto reason = [&](const std::string& id) { return assess(ms.at(id), targets).reason; };
  assert(assess(ms.at("machine-Ok"), targets).cloneable);
  assert(*assess(ms.at("machine-Ok"), targets).n == 7);
  assert(assess(ms.at("machine-Handoff"), targets).cloneable);
  assert(*assess(ms.at("machine-Handoff"), targets).n == 4);  // a handoff folds no cells
  assert(reason("machine-NoAgent") == "no-agentic-action");
  assert(reason("machine-HandoffElsewhere") == "no-agentic-action");
  assert(reason("machine-NoFanout") == "no-fanout");
  assert(reason("machine-Bus") == "bus-target");
  assert(reason("machine-Safety") == "life-safety");
  assert(reason("machine-Fixture") == "fixture");
  assert(reason("machine-Out") == "opted-out");
  assert(reason("machine-WideIn") == "input-too-long");
  assert(reason("machine-WideOut") == "output-too-long");
  assert(reason("machine-NoMapping") == "input-too-long");
  const Verdict fan = assess(ms.at("machine-WideFan"), targets);
  assert(!fan.cloneable && fan.reason == "fanout-too-wide" && *fan.n == 22);
  assert(!assess(ms.at("machine-Bus"), targets).n);  // n only once rule 9 is evaluated

  // A machine with no file: neither a handoff source nor a bus target.
  Machine bare = clone_fixture("Handoff.json", R"({"interconnections": [{"type": "document-workflow-handoff", "sourceMachine": "Handoff"}]})");
  bare.sourceFile.clear();
  assert(assess(bare, targets).reason == "no-agentic-action");

  // The listing: sorted by id, clones left out, null reason/n where they apply.
  Machine clone = ms.at("machine-Ok");
  clone.id = "machine-Ok.cpp-1.env-1";
  clone.cloneOf = "machine-Ok";
  ms[clone.id] = clone;
  const Json listed = listing(ms).at("machines");
  assert(listed.array().size() == ms.size() - 1);
  for (size_t i = 1; i < listed.array().size(); ++i)
    assert(listed.array()[i - 1].at("id").as_string() < listed.array()[i].at("id").as_string());
  for (const auto& e : listed.array()) {
    assert(e.at("id").as_string() != clone.id);
    if (e.at("id").as_string() == "machine-Ok") assert(e.at("reason").is_null() && e.at("n").as_number() == 7);
    if (e.at("id").as_string() == "machine-Bus") assert(e.at("reason").as_string() == "bus-target" && e.at("n").is_null());
  }

  // The block space.
  Space space;
  auto mk = [](const std::string& id, int block, long gen) {
    Clone c; c.cloneId = id; c.machineId = "machine-Ok"; c.envelopeId = "e-" + id; c.block = block; c.generation = gen;
    c.inputLength = 4; c.outputLength = 3; c.fanoutLength = 3;
    return c;
  };
  assert(*space.lowest_free_block() == 0);
  space.add(mk("a", 0, 0));
  space.add(mk("b", 1, 0));
  assert(*space.lowest_free_block() == 2 && space.live_of("machine-Ok") == 2);
  assert(space.recycle("a") == 1);  // generation 0 → 1
  assert(*space.lowest_free_block() == 0 && space.generation(0) == 1 && space.generation(1) == 0);
  space.add(mk("c", 0, space.generation(0)));
  assert(space.by_envelope("e-c")->generation == 1);
  const Json j = space.by_id("c")->to_json();
  assert(j.at("block").at("offset").as_number() == kBandOffset);
  assert(j.at("input").at("offset").as_number() == kBandOffset && j.at("input").at("length").as_number() == 4);
  assert(j.at("output").at("offset").as_number() == kBandOffset + 16);
  assert(j.at("fanout").at("offset").as_number() == kBandOffset + 32 && j.at("fanout").at("length").as_number() == 3);
  assert(j.at("bus").at("offset").as_number() == kBandOffset + 48 && j.at("bus").at("length").as_number() == 4);
  const Json j1 = space.by_id("b")->to_json();
  assert(j1.at("block").at("offset").as_number() == kBandOffset + 64);
  bool threw = false;
  try { space.recycle("a"); } catch (const std::out_of_range&) { threw = true; }
  assert(threw);
  assert(space.live().front().cloneId == "c" && space.live().back().cloneId == "b");
  std::cout << "clone space: ok\n";
}


// The transition rule (RealityEngine_CI#1028, MACHINE_CONCEPT §1; owner,
// 2026-12-20). Each CES is a regular expression and the Active attribute is a
// parse of it: initial events are always Active, so a word may start at any
// step, and a final event presents at step t exactly when the run of ISREs
// ending at t is a word. A matched event keeps nothing; the next Active set is
// the initial events plus every follower of every matched event, its own
// self-loop included. Letters are two-cell vectors under equals:
// a = (1, 0), b = (0, 1), c = (1, 1).
namespace rule {
struct Ev { std::string id; char letter; bool initial, final; std::vector<std::string> next; };
Vector letter(char l) { return l == 'a' ? Vector{1, 0} : l == 'b' ? Vector{0, 1} : Vector{1, 1}; }
Machine machine(const std::vector<Ev>& events) {
  std::string evs;
  for (const auto& e : events) {
    const Vector l = letter(e.letter);
    std::string next;
    for (const auto& n : e.next) next += (next.empty() ? "\"" : ",\"") + n + "\"";
    evs += std::string(evs.empty() ? "" : ",") + "{\"id\":\"" + e.id + "\",\"isInitial\":" + (e.initial ? "true" : "false") +
           ",\"elements\":[{\"value\":" + (l[0] > 0 ? "1" : "0") + "},{\"value\":" + (l[1] > 0 ? "1" : "0") + "}]" +
           ",\"nextEventIds\":[" + next + "]" +
           (e.final ? ",\"outputEvents\":[{\"id\":\"" + e.id + "-out\",\"vector\":[1]}]" : "") + "}";
  }
  return load_machine_from_json_string(
      R"({"version": "1.0.0", "machine": {"name": "Rule", "matchAlgorithm": "equals", "arbiterRule": "passthrough",
          "perceptualMapping": {"input": {"offset": 0, "length": 2}, "output": {"offset": 2, "length": 1}},
          "sequences": [{"id": "s", "events": [)" + evs + "]}]}}",
      "machine-rule");
}
std::vector<int> presentations(const std::vector<Ev>& events, const std::string& series) {
  Machine m = machine(events);
  std::vector<int> got;
  for (size_t i = 0; i < series.size(); ++i) {
    auto r = m.process_input(letter(series[i]));
    if (!r.sequenceResults.at("s").assertedOutputs.empty()) got.push_back(static_cast<int>(i) + 1);
  }
  return got;
}
}  // namespace rule

static void verify_transition_rule_is_the_parse_of_the_expression() {
  using rule::Ev;
  // c*(a+b)*c: words c, cc, cac, cbc, caac, ...; a lone c is a word, so the
  // final c is initial as well.
  const std::vector<Ev> cStarABStarC{{"e1", 'c', true, false, {"e1", "e2", "e3", "e4"}},
                                     {"e2", 'a', false, false, {"e2", "e3", "e4"}},
                                     {"e3", 'b', false, false, {"e2", "e3", "e4"}},
                                     {"e4", 'c', true, true, {}}};
  const std::vector<Ev> cABc{{"e1", 'c', true, false, {"e2", "e3"}},
                             {"e2", 'a', false, false, {"e4"}},
                             {"e3", 'b', false, false, {"e4"}},
                             {"e4", 'c', false, true, {}}};
  const std::vector<Ev> ccc{{"e1", 'c', true, false, {"e2"}}, {"e2", 'c', false, false, {"e3"}}, {"e3", 'c', false, true, {}}};
  const std::vector<Ev> cStar{{"e1", 'c', true, true, {"e1"}}};
  const std::vector<Ev> abPlus{{"a", 'a', true, false, {"b"}}, {"b", 'b', false, true, {"b"}}};
  // (a+b)+c: the RealityEngine_CI#1028 probe CES (written there as (a+b)*c).
  const std::vector<Ev> abPlusC{{"a", 'a', true, false, {"a", "b", "c"}},
                                {"b", 'b', true, false, {"a", "b", "c"}},
                                {"c", 'c', false, true, {}}};
  struct Case { const char* name; const std::vector<Ev>* ces; const char* series; std::vector<int> want; };
  const std::vector<Case> cases{
      {"c*(a+b)*c <c>", &cStarABStarC, "c", {1}},
      {"c*(a+b)*c <c,c,c>", &cStarABStarC, "ccc", {1, 2, 3}},
      {"c*(a+b)*c <c,a,c>", &cStarABStarC, "cac", {1, 3}},
      {"c*(a+b)*c <c,a,b,c>", &cStarABStarC, "cabc", {1, 4}},
      {"c*(a+b)*c <a,c>", &cStarABStarC, "ac", {2}},
      {"c(a+b)c <c,c,c>", &cABc, "ccc", {}},
      {"c(a+b)c <c,a,c>", &cABc, "cac", {3}},
      {"c(a+b)c <c,b,c>", &cABc, "cbc", {3}},
      {"ccc <c,c>", &ccc, "cc", {}},
      {"ccc <c,c,c>", &ccc, "ccc", {3}},
      {"ccc <c,c,a,c>", &ccc, "ccac", {}},
      {"c* <c>", &cStar, "c", {1}},
      {"c* <c,c,c>", &cStar, "ccc", {1, 2, 3}},
      {"ab+ <a,b,b>", &abPlus, "abb", {2, 3}},
      {"ab+ <a,b,a,b>", &abPlus, "abab", {2, 4}},
      {"(a+b)+c <a,c,c>", &abPlusC, "acc", {2}},
      {"(a+b)+c <a,c,a,c>", &abPlusC, "acac", {2, 4}},
  };
  for (const auto& c : cases) {
    const auto got = rule::presentations(*c.ces, c.series);
    if (got != c.want) {
      std::cerr << "transition rule: " << c.name << ": presented at";
      for (int g : got) std::cerr << " " << g;
      std::cerr << "\n";
    }
    assert(got == c.want);
  }
  // A matched final event is inactive at the next step unless a matched event
  // passed it Active; a matched non-initial event without followers likewise;
  // a final event that does not match presents nothing and passes nothing on.
  Machine m = rule::machine({{"a", 'a', true, false, {"b", "d"}}, {"b", 'b', false, true, {}}, {"d", 'b', false, false, {}}});
  m.process_input(rule::letter('a'));
  auto r = m.process_input(rule::letter('b'));
  assert((r.sequenceResults.at("s").matchedVectors == std::vector<std::string>{"b", "d"}));
  r = m.process_input(rule::letter('b'));
  assert(r.sequenceResults.at("s").matchedVectors.empty());
  m.process_input(rule::letter('a'));
  r = m.process_input(rule::letter('c'));
  assert(r.sequenceResults.at("s").assertedOutputs.empty() && r.sequenceResults.at("s").activatedVectors.empty());
  std::cout << "  ✓ the transition rule is the parse of the expression (#248)\n";
}

// SURFACE_SPEC "A machine's alphabets" (RealityEngine_CI#1029): {"value": -1}
// accepts every input cell before any comparator; misuse is refused like a
// machine that is not disjoint. FOLD_PLACEMENT.md: a chain fold reads each
// contribution as the nearest member of the output alphabet (Machines#503).
static void verify_dont_care_and_alphabet_fold() {
  const std::string dc = R"({"version": "1.0.0", "machine": {"name": "DC", "matchAlgorithm": "equals",
    "perceptualMapping": {"input": {"offset": 0, "length": 2}, "output": {"offset": 2, "length": 2}},
    "sequences": [{"id": "set", "events": [
      {"id": "e", "isInitial": true, "elements": [{"value": 1}, {"value": -1}],
       "outputEvents": [{"id": "o", "vector": [1, 0]}]}]}]}})";
  Machine m = load_machine_from_json_string(dc, "machine-dc");
  const auto events = m.sequence_map().at("set").all_vectors();
  assert(events.size() == 1);
  const RealityEvent& e = events[0];
  assert(e.elements[1].dontCare && !e.elements[0].dontCare);
  const std::vector<std::optional<ComparatorType>> overrides{
    std::nullopt, ComparatorType::Equals, ComparatorType::Gte, ComparatorType::Threshold, ComparatorType::Pattern};
  for (const auto& o : overrides) {
    for (double cell : {0.0, 1.0, 0.5, 7.0}) assert(e.match({1.0, cell}, o).matched);
    assert(!e.match({0.0, 1.0}, o).matched);
  }
  assert(m.outputAlphabet == std::vector<double>({0.0, 1.0}));

  const std::vector<std::string> misuse{
    R"({"version": "1.0.0", "machine": {"name": "Bad", "sequences": [{"id": "s", "events": [{"id": "e", "isInitial": true, "elements": [{"value": -1, "threshold": 0.5}]}]}]}})",
    R"({"version": "1.0.0", "machine": {"name": "Bad", "sequences": [{"id": "s", "events": [{"id": "e", "isInitial": true, "elements": [{"value": -1, "comparatorType": "equals"}]}]}]}})",
    R"({"version": "1.0.0", "machine": {"name": "Bad", "sequences": [{"id": "s", "events": [{"id": "e", "isInitial": true, "elements": [{"value": 1}], "outputEvents": [{"id": "o", "vector": [1, -1]}]}]}]}})"};
  for (const auto& doc : misuse) {
    bool refused = false;
    try { load_machine_from_json_string(doc, "machine-bad"); }
    catch (const DontCareMisuse& x) {
      refused = x.machine == "Bad" && x.events == std::vector<std::string>{"e"} && x.error == "don't-care symbol misused";
    }
    assert(refused);
  }
  load_machine_from_json_string(R"({"version": "1.0.0", "machine": {"name": "Ok", "sequences": [{"id": "s", "events": [{"id": "e", "isInitial": true, "elements": [{"value": -1.0, "metadata": {}}]}]}]}})", "machine-ok");

  const std::vector<double> ifrs{0.0, 0.5, 1.0};
  assert(*fold_outputs({{0.5, 0, 0, 0}}, OutputMergeTransformation::Join, std::nullopt, &ifrs) == Vector({0.5, 0, 0, 0}));
  assert(*fold_outputs({{0.5, 0, 0, 0}, {0, 1, 0, 0}}, OutputMergeTransformation::Join, std::nullopt, &ifrs) == Vector({0.5, 1, 0, 0}));
  const std::vector<double> ints{0, 1, 2, 3};
  assert(*fold_outputs({{1, 0, 2.9999999996, -1}, {1, 1, 1}}, OutputMergeTransformation::Join, std::nullopt, &ints) == Vector({1, 1, 3, 0}));
  assert(*fold_outputs({{0.75}}, OutputMergeTransformation::Join, std::nullopt, &ifrs) == Vector({1.0}));
}

// FOLD_PLACEMENT.md "How a contribution is read" and SURFACE_SPEC 1.6.0 "The
// comparator names, and what a load does with any other".
static void verify_cell_read_and_comparator_names() {
  const std::vector<double> ifrs{0.0, 0.5, 1.0};
  auto bin = [&](const std::vector<Vector>& v, OutputMergeTransformation t) { return *binary_fold(v, t, std::nullopt); };
  assert(bin({{0.5, 0.49999, 0, 1}}, OutputMergeTransformation::Join) == Vector({1, 0, 0, 1}));
  assert(bin({{0.5, 0, 0, 0}, {0, 1, 0, 0}}, OutputMergeTransformation::Join) == Vector({1, 1, 0, 0}));
  assert(bin({{0.3, 0.5, 0, 0}}, OutputMergeTransformation::Or) == Vector({0, 1, 0, 0}));
  assert(bin({{0.5, 0.4}, {1, 1}}, OutputMergeTransformation::And) == Vector({1, 0}));
  // NaN reads -1, the don't-care, and abstains (owner, 2026-12-14).
  const double nan = std::nan("");
  assert(bin({{nan, 2}}, OutputMergeTransformation::Join) == Vector({0, 1}));
  assert(bin({{nan}, {1}}, OutputMergeTransformation::And) == Vector({1}));
  assert(bin({{nan}, {0}}, OutputMergeTransformation::Or) == Vector({0}));
  assert(bin({{nan}, {nan}}, OutputMergeTransformation::Nor) == Vector({0}));
  assert(*fold_outputs({{0.5, 0, 0, 0}}, OutputMergeTransformation::Join, std::nullopt, &ifrs) == Vector({0.5, 0, 0, 0}));

  auto doc = [](const std::string& read) {
    return R"({"version": "1.0.0", "machine": {"name": "R", "perceptualMapping": {"input": {"offset": 0, "length": 1}, "output": {"offset": 1, "length": 1})" + read +
           R"(}, "sequences": [{"id": "s", "events": [{"id": "e", "isInitial": true, "elements": [{"value": 1}], "outputEvents": [{"id": "o", "vector": [0.5]}]}]}]}})";
  };
  Machine absent = load_machine_from_json_string(doc(""), "machine-r");
  assert(!absent.perceptualMapping->outputCellRead && !binary_read(*absent.perceptualMapping));
  assert(!to_json(*absent.perceptualMapping).object().count("outputCellRead"));
  Machine binary = load_machine_from_json_string(doc(R"(, "outputCellRead": "binary")"), "machine-r");
  assert(binary_read(*binary.perceptualMapping));
  assert(to_json(*binary.perceptualMapping).at("outputCellRead").as_string() == "binary");
  Machine alphabet = load_machine_from_json_string(doc(R"(, "outputCellRead": "alphabet")"), "machine-r");
  assert(!binary_read(*alphabet.perceptualMapping));
  assert(to_json(*alphabet.perceptualMapping).at("outputCellRead").as_string() == "alphabet");
  for (const std::string bad : {R"("Binary")", R"("round")", "1", "null"}) {
    bool refused = false;
    try { load_machine_from_json_string(doc(R"(, "outputCellRead": )" + bad), "machine-r"); }
    catch (const std::runtime_error&) { refused = true; }
    assert(refused);
  }

  assert(comparator_from_declared("exact") == ComparatorType::Gte);
  assert(comparator_from_declared("fuzzy") == ComparatorType::Gte);
  assert(comparator_from_declared("Custom") == ComparatorType::Custom);
  assert(comparator_from_declared("EQUALS") == ComparatorType::Equals);
  const Json w = json::parse(R"({"name": "W", "matchAlgorithm": "Custom", "sequences": [{"id": "s", "events": [
    {"id": "a", "isInitial": true, "elements": [{"value": 1, "comparatorType": "exact"}, {"value": 1, "comparatorType": "fuzzy"},
     {"value": 1, "comparatorType": "exact"}, {"value": 1, "comparatorType": "EQUALS"}]}]}]})");
  assert(comparator_warnings("W", w) == std::vector<std::string>({
    "comparator warning: machine W: matchAlgorithm \"Custom\" is not implemented; matched as equals",
    "comparator warning: machine W: comparatorType \"exact\" is unknown; matched as gte",
    "comparator warning: machine W: comparatorType \"fuzzy\" is unknown; matched as gte"}));
  // A machine with an unknown comparator loads (it used to throw), and its
  // element matches as gte, not as the machine's equals.
  Machine g = load_machine_from_json_string(R"({"version": "1.0.0", "machine": {"name": "G", "matchAlgorithm": "equals", "sequences": [{"id": "s", "events": [{"id": "a", "isInitial": true, "elements": [{"value": 1, "comparatorType": "fuzzy"}]}]}]}})", "machine-g");
  assert(g.sequence_map().at("s").all_vectors()[0].match({0.7}).matched);
}

// Latched and single-shot outputs (SURFACE_SPEC 1.6.3, RealityEngine_CI#1028
// part 2). latchedOutput on the event, CES or machine, nearest wins; declared
// nowhere, single-shot. A single-shot cell goes to -1 the step after it is
// presented and stays there; a latched one holds through a hold entry.
static void verify_latched_outputs() {
  auto machine = [](const std::string& machineLatch, const std::string& seqLatch, const std::string& eventLatch) {
    return load_machine_from_json_string(
        R"({"version": "1.0.0", "machine": {"name": "L")" + machineLatch +
        R"(, "perceptualMapping": {"input": {"offset": 0, "length": 1}, "output": {"offset": 10, "length": 2}},
            "sequences": [{"id": "s")" + seqLatch + R"(, "events": [{"id": "e", "isInitial": true)" + eventLatch +
        R"(, "elements": [{"value": 1}], "outputEvents": [{"id": "o", "vector": [1, 0]}]}]}]}})",
        "machine-l");
  };
  Vector fire(16, 0.0), quiet(16, 0.0);
  fire[0] = 1.0;
  auto holds = [](const SimulationStep& st) {
    int n = 0;
    for (const auto& op : st.mergeBatch) if (op.hold) ++n;
    return n;
  };
  auto osreAt = [](const PerceptualSpaceRuntime& sim, int cell) {
    const auto history = sim.osre_history();
    for (const auto& c : history.back().nonZero) if (c.index == cell) return c.value;
    return 0.0;
  };

  // The resolution order.
  assert(!machine("", "", "").output_latched("s", "e"));
  assert(machine(R"(, "latchedOutput": true)", "", "").output_latched("s", "e"));
  assert(!machine(R"(, "latchedOutput": true)", R"(, "latchedOutput": false)", "").output_latched("s", "e"));
  assert(machine(R"(, "latchedOutput": false)", R"(, "latchedOutput": false)", R"(, "latchedOutput": true)").output_latched("s", "e"));
  assert(!machine(R"(, "latchedOutput": true)", "", R"(, "latchedOutput": false)").output_latched("s", "e"));

  // Single-shot: presented at 0, -1 from 1 on with no entry, presented again at 3.
  {
    PerceptualSpaceRuntime sim(16);
    sim.add_machine(machine("", "", ""));
    auto s0 = sim.process_immediate(fire);
    assert(s0.perceptualSpace[10] == 1.0 && s0.perceptualSpace[11] == 0.0);
    auto s1 = sim.process_immediate(quiet);
    assert(s1.mergeBatch.empty());
    assert(s1.perceptualSpace[10] == -1.0 && s1.perceptualSpace[11] == -1.0);
    assert(osreAt(sim, 10) == -1.0 && osreAt(sim, 11) == -1.0);
    auto s2 = sim.process_immediate(quiet);
    assert(s2.perceptualSpace[10] == -1.0 && s2.perceptualSpace[11] == -1.0);
    const auto isre = sim.isre_history();
    for (const auto& c : isre.back().nonZero) assert(c.value != -1.0);
    auto s3 = sim.process_immediate(fire);
    assert(s3.perceptualSpace[10] == 1.0 && s3.perceptualSpace[11] == 0.0);
    // A final event that matches on the next step keeps the cell.
    auto s4 = sim.process_immediate(fire);
    assert(s4.perceptualSpace[10] == 1.0);
  }

  // Latched: a hold entry re-presents the held values until reset.
  {
    PerceptualSpaceRuntime sim(16);
    sim.add_machine(machine(R"(, "latchedOutput": true)", "", ""));
    sim.process_immediate(fire);
    auto s1 = sim.process_immediate(quiet);
    assert(holds(s1) == 1 && s1.mergeBatch.size() == 1);
    const auto& h = s1.mergeBatch.front();
    assert(h.sequenceIds.empty() && h.provenance.empty() && h.values == Vector({1.0, 0.0}));
    assert(s1.perceptualSpace[10] == 1.0 && s1.perceptualSpace[11] == 0.0);
    auto s2 = sim.process_immediate(quiet);
    assert(holds(s2) == 1 && s2.perceptualSpace[10] == 1.0);
    sim.reset();
    auto s3 = sim.process_immediate(quiet);
    assert(holds(s3) == 0 && s3.perceptualSpace[10] == 0.0);
  }

  // A snapshot keeps the held cells and a restore re-instantiates them
  // (`heldAfter`, RealityEngine_CI#1108): latched cells hold again, and an
  // unlatched region is still committed -1.
  {
    PerceptualSpaceRuntime sim(16);
    sim.add_machine(machine(R"(, "latchedOutput": true)", "", ""));
    sim.process_immediate(fire);
    const auto held = sim.held_snapshot();
    assert(held.size() == 1 && held.front().machine == "L" && held.front().region.offset == 10);
    assert(held.front().latched == (std::vector<std::pair<int, double>>{{10, 1.0}, {11, 0.0}}));
    sim.reset();
    assert(sim.held_snapshot().empty());
    std::set<std::string> scope{"L"};
    sim.restore_held(scope, held);
    auto s1 = sim.process_immediate(quiet);
    assert(holds(s1) == 1 && s1.perceptualSpace[10] == 1.0);
    // Out of scope: nothing is installed.
    sim.reset();
    sim.restore_held({"other"}, held);
    assert(sim.held_snapshot().empty());
  }
  {
    PerceptualSpaceRuntime sim(16);
    sim.add_machine(machine("", "", ""));
    sim.process_immediate(fire);
    const auto held = sim.held_snapshot();
    assert(held.size() == 1 && held.front().latched.empty());
    sim.reset();
    sim.restore_held({"L"}, held);
    auto s1 = sim.process_immediate(quiet);
    assert(s1.mergeBatch.empty() && s1.perceptualSpace[10] == -1.0 && s1.perceptualSpace[11] == -1.0);
  }

  // The arbiter reads -1 as an abstention.
  {
    auto contribution = [](double v, const std::string& origin) {
      Contribution c;
      c.cell = 3; c.value = v; c.provider = "machine"; c.originId = origin; c.cesId = "s"; c.outputVectorId = "0";
      return c;
    };
    std::optional<ArbitrationRecord> rec;
    ArbitrationEntry minEntry;
    minEntry.rule = "MIN";
    assert(resolve_cell(3, 0, {contribution(-1.0, "a"), contribution(0.4, "b")}, &minEntry, rec) == 0.4);
    assert(resolve_cell(3, 0, {contribution(-1.0, "a"), contribution(-1.0, "b")}, &minEntry, rec) == -1.0);
  }
}

int main() {
  verify_instance_clock();
  verify_latched_outputs();
  verify_dont_care_and_alphabet_fold();
  verify_transition_rule_is_the_parse_of_the_expression();
  verify_cell_read_and_comparator_names();
  verify_clone_space();
  verify_fold_declared_rule();
  // Minted ids are time-ordered UUIDs (RealityEngine_CI#518, #281): canonical
  // form, version 7, distinct, and strictly increasing in creation order, so two
  // machines on one region sort the same way on every engine.
  {
    std::string prev;
    for (int i = 0; i < 2000; ++i) {
      const std::string id = make_id("machine");
      assert(id.size() == std::string("machine-").size() + 36);
      assert(id.compare(0, 8, "machine-") == 0);
      const std::string u = id.substr(8);
      assert(u[8] == '-' && u[13] == '-' && u[18] == '-' && u[23] == '-');
      assert(u[14] == '7');
      assert(u[19] == '8' || u[19] == '9' || u[19] == 'a' || u[19] == 'b');
      assert(u > prev);
      prev = u;
    }
  }

  {
    RealityEvent v({VectorElement{1.0, ComparatorType::Gte, 0.5}}, true, "v");
    assert(v.match({0.75}).matched);
    assert(!v.match({0.25}).matched);
  }

  {
    Machine m = make_rs_like_machine();
    auto r1 = m.process_input({1.0, 0.0});
    assert(r1.arbiterMetadata.shouldOutput == false);
    auto r2 = m.process_input({0.0, 1.0});
    assert(r2.arbiterMetadata.shouldOutput == true);
    assert(r2.machineOutput.has_value());
  }

  // The configured simulation (SURFACE_SPEC.md, "Already-settled instances",
  // RealityEngine_CI#489): maxSteps bounds the walk, and a live run ends on the
  // step that finishes it rather than on the call after.
  {
    PerceptualSpaceRuntime sim(16);
    assert(!sim.is_configured());
    sim.configure({{1.0, 0.0}, {0.0, 1.0}, {1.0, 1.0}}, RegionMapping{3, 2}, 100, 2);
    assert(sim.is_configured());
    sim.start();
    assert(sim.is_running());
    assert(sim.step().has_value());
    assert(sim.is_running());
    assert(sim.step().has_value());
    assert(!sim.is_running());           // maxSteps reached on this step
    assert(!sim.step().has_value());     // and the walk is done
    assert(sim.current_step() == 2);
    assert(sim.is_configured());         // reset/stop keep the configuration
  }

  // The step completion point (RealityEngine_CI#375): onStepCommitted fires
  // with each step's number once its (ISRE, OSRE) pair is in the histories,
  // numbered from 0, and with -1 when reset clears them.
  {
    PerceptualSpaceRuntime sim(16);
    std::vector<long> committed;
    sim.onStepCommitted = [&](long step) {
      committed.push_back(step);
      if (step >= 0) {
        // The pair the completion announces is already there, both halves.
        assert(!sim.isre_history().empty() && sim.isre_history().back().stepNumber == step);
        assert(!sim.osre_history().empty() && sim.osre_history().back().stepNumber == step);
      }
    };
    sim.process_immediate(Vector(16, 0.0));
    sim.process_immediate(Vector(16, 0.0));
    sim.reset();
    sim.process_immediate(Vector(16, 0.0));
    assert((committed == std::vector<long>{0, 1, -1, 0}));
  }

  // GET /api/arbitration with retention off serves the LATEST step's records
  // (RealityEngine_CI#296, baseline finding A). It read the newest-first step
  // history from the back -- the oldest retained step -- so a contended step
  // followed by a quiet one still reported the contended step, and a quiet step
  // followed by a contended one reported nothing (the C++ half of #283).
  {
    PerceptualSpaceRuntime sim(32);
    sim.add_machine(make_output_machine("machine-arb-a", 1.0));
    sim.add_machine(make_output_machine("machine-arb-b", 1.0));
    Vector fire(32, 0.0);
    fire[0] = 1.0;
    const Vector quiet(32, 0.0);
    auto contends_20 = [&] {
      const auto& recs = sim.last_arbitration();
      return recs.size() == 1 && recs.front().cell == 20 && recs.front().contributors.size() == 2;
    };

    assert(sim.last_arbitration().empty());
    sim.process_immediate(quiet);
    sim.process_immediate(fire);
    assert(contends_20());                      // the latest step, not step 0
    sim.process_immediate(quiet);
    assert(sim.last_arbitration().empty());     // a quiet step replaces it
    sim.set_history_limit(0);
    sim.process_immediate(fire);
    assert(contends_20());                      // independent of historyLimit
    sim.reset();
    assert(sim.last_arbitration().empty());     // a reset ends every step
  }

  // Reset returns every event to its loaded state, wasJustMatched included
  // (SURFACE_SPEC.md, "Already-settled instances", RealityEngine_CI#464). It
  // kept the last match here and on Scala while LSP cleared it, so 20 of 21
  // machines exported differently across runtimes immediately after a reset.
  {
    Machine m = make_rs_like_machine();
    m.process_input({1.0, 0.0});
    m.process_input({0.0, 1.0});
    auto driven = m.all_sequences().front();
    assert((*driven.get_vector("terminal"))->was_just_matched());
    m.reset();
    for (const auto& v : m.all_sequences().front().all_vectors()) {
      assert(!v.was_just_matched());
      assert(v.is_active() == v.isInitial);
    }
  }

  {
    Machine m = make_rs_like_machine();
    PerceptualSpaceRuntime sim(256);
    sim.add_machine(m);
    Vector ps(256, 0.0);
    ps[0] = 1.0;
    auto s1 = sim.process_immediate(ps);
    assert(s1.machineResults.count("machine-test") == 1);
    ps[0] = 0.0;
    ps[1] = 1.0;
    auto s2 = sim.process_immediate(ps);
    assert(s2.perceptualSpace[10] == 1.0);
  }

  {
    PerceptualSpaceRuntime sim(256);
    sim.add_machine(make_output_machine("machine-b", 0.8));
    sim.add_machine(make_output_machine("machine-a", 0.2));
    Vector ps(256, 0.0);
    ps[0] = 1.0;
    auto step = sim.process_immediate(ps);
    assert(step.machineResults.count("machine-a") == 1);
    assert(step.machineResults.count("machine-b") == 1);
    // Two machines contending for cell 20, asserting 0.2 and 0.8. This used to
    // resolve to 0.8: the arbiter saw the raw asserted values, because the fold
    // sat beside the machine's step rather than in it.
    //
    // It resolves to 1.0 now, and the reason is worth stating rather than
    // patching. Neither machine declares an outputMergeTransformation, so both
    // fold under the default "or" — and "or" is a Boolean gate defined over
    // assertion, not magnitude, so 0.2 and 0.8 both leave the fold as 1.0.
    // Moving the fold in front of arbitration therefore binarises every
    // non-binary asserted output in the corpus.
    //
    // That is FOLD_PLACEMENT.md 2 meeting the default transformation, and it is
    // why the two corpus machines carrying a severity ladder over {0..4} —
    // FallDetection and FallSensorMotionPreaggregator — now declare
    // `outputMergeTransformation: "join"`. join is max over the chain, so their
    // ladders survive the fold intact. The remaining 1326 machines assert only
    // 0 and 1, where "or" is already the identity on a single contributor.
    //
    // These two synthetic machines declare nothing and so still fold under "or",
    // which is what this assertion pins: the default binarises, and a machine
    // whose outputs carry magnitude has to say so.
    assert(step.perceptualSpace[20] == 1.0);
  }

  {
    // Boolean gates — unchanged behaviour. All 1273 corpus machines fold with
    // these and none of them declares a chain top, so this block is the
    // regression that the multi-valued transformations were added beside the
    // Boolean path rather than through it.
    const std::vector<Vector> none{};
    // No completed Reality Event means no output presented, which is not the
    // same as presenting zeros — the PE would clear a region no machine wrote.
    assert(!fold_outputs(none, OutputMergeTransformation::Or).has_value());
    assert(!fold_outputs(none, OutputMergeTransformation::Meet).has_value());

    const std::vector<Vector> mixed{{1.0, 1.0, 0.0}, {1.0, 0.0, 0.0}};
    assert(*fold_outputs(mixed, OutputMergeTransformation::Or)   == Vector({1.0, 1.0, 0.0}));
    assert(*fold_outputs(mixed, OutputMergeTransformation::And)  == Vector({1.0, 0.0, 0.0}));
    assert(*fold_outputs(mixed, OutputMergeTransformation::Xor)  == Vector({0.0, 1.0, 0.0}));
    assert(*fold_outputs(mixed, OutputMergeTransformation::Nor)  == Vector({0.0, 0.0, 1.0}));
    assert(*fold_outputs(mixed, OutputMergeTransformation::Nand) == Vector({0.0, 1.0, 1.0}));

    // Widest contributor wins the width; a short one contributes 0 past its
    // end rather than truncating its peers.
    const std::vector<Vector> ragged{{1.0}, {0.0, 1.0}};
    assert(*fold_outputs(ragged, OutputMergeTransformation::Or) == Vector({1.0, 1.0}));

    // Names round-trip, including the multi-valued ones the API offers.
    for (const auto* name : {"or", "and", "xor", "nor", "nand", "meet", "join",
                             "strong-conjunction", "strong-disjunction",
                             "discrete-median"}) {
      assert(to_string(output_merge_from_string(name)) == std::string(name));
    }
    bool rejectedName = false;
    try { (void)output_merge_from_string("median"); }
    catch (const std::invalid_argument&) { rejectedName = true; }
    assert(rejectedName);
  }

  {
    // Worked examples from the specification, chain {0..3}.
    assert(fold_scalar({1, 1, 1}, OutputMergeTransformation::StrongDisjunction, 3) == 3);
    assert(fold_scalar({3, 3, 2}, OutputMergeTransformation::StrongConjunction, 3) == 2);
    assert(fold_scalar({3, 3, 0}, OutputMergeTransformation::StrongConjunction, 3) == 0);
    assert(fold_scalar({3, 3, 0, 3}, OutputMergeTransformation::DiscreteMedian, 3) == 3);
    assert(fold_scalar({3, 1, 2}, OutputMergeTransformation::Meet, 3) == 1);
    assert(fold_scalar({3, 1, 2}, OutputMergeTransformation::Join, 3) == 3);

    // Even n takes floor(median) — the lower of the two middle elements, by
    // selection and never by division.
    assert(fold_scalar({0, 1, 2, 3}, OutputMergeTransformation::DiscreteMedian, 3) == 1);

    // Not idempotent, deliberately: ⊕ saturates and ⊙ extinguishes.
    assert(fold_scalar({1, 1}, OutputMergeTransformation::StrongDisjunction, 3) == 2);
    assert(fold_scalar({1, 1}, OutputMergeTransformation::StrongConjunction, 3) == 0);

    verify_mv_transform_properties();
    verify_de_morgan_duality();

    // FallDetection's severity ladder — the machine that exposed the problem.
    // It ranges over {0..4} while declaring 4 bits, so k=15 (the representable
    // maximum) would put ⊕ at 14, outside the alphabet entirely. That is why k
    // is a parameter and not derived from bitsPerElement.
    const std::vector<long long> ladder{0, 1, 2, 3, 4, 4, 0};
    assert(fold_scalar(ladder, OutputMergeTransformation::StrongDisjunction, 4) == 4);
    assert(fold_scalar(ladder, OutputMergeTransformation::StrongDisjunction, 15) == 14);
    // Meet, join and median take no k and are unaffected by the question.
    for (const std::optional<int> k : {std::optional<int>(4), std::optional<int>(15),
                                       std::optional<int>()}) {
      assert(fold_scalar(ladder, OutputMergeTransformation::Meet, k) == 0);
      assert(fold_scalar(ladder, OutputMergeTransformation::Join, k) == 4);
      assert(fold_scalar(ladder, OutputMergeTransformation::DiscreteMedian, k) == 2);
    }

    // Absent chain top: the Łukasiewicz pair REFUSES rather than assuming one.
    //
    // A Boolean-chain fallback (k = 1) was tried and is unsound in both
    // directions. ⊕ clamps, so the ladder above folds to 1 — the flattening
    // this vocabulary exists to prevent, reintroduced through the parameter.
    // ⊙ does not clamp: its closure bound holds only while every xᵢ ≤ k, so
    // the same ladder at k = 1 yields 8, outside both the chain {0,1} and the
    // machine's alphabet {0..4}. Smallest witness: k = 1 over [2,2] gives 3.
    //
    // Refusal is the only answer that neither flattens nor fabricates, and it
    // is what Scala and LSP do, so the three runtimes cannot diverge here.
    const std::vector<Vector> binary{{1.0, 1.0, 0.0}, {1.0, 0.0, 0.0}};
    assert(!fold_outputs(binary, OutputMergeTransformation::StrongDisjunction).has_value());
    assert(!fold_outputs(binary, OutputMergeTransformation::StrongConjunction).has_value());
    // With a chain top they fold normally, including on binary input.
    assert(*fold_outputs(binary, OutputMergeTransformation::StrongDisjunction, 1) ==
           *fold_outputs(binary, OutputMergeTransformation::Or));
    assert(*fold_outputs(binary, OutputMergeTransformation::StrongConjunction, 1) ==
           *fold_outputs(binary, OutputMergeTransformation::And));
    // The witness itself: k = 1 over inputs above the chain violates closure,
    // which is why no degenerate default is safe.
    assert(*fold_outputs({{2.0}, {2.0}}, OutputMergeTransformation::StrongConjunction, 1)
           == Vector({3.0}));
    // Meet, Join and DiscreteMedian take no k and are unaffected by its absence
    // — asserted above across k = 4, 15 and absent.

    // join clamps each read to k, so a contribution above the chain cannot let
    // arrival order decide the answer. Without the clamp the early exit stopped
    // the scan at whatever arrived first: [1,3,5] at k=3 gave 3 and [5,3,1]
    // gave 5. Off-chain input is a malformed corpus, but a fold whose answer
    // depends on ordering is exactly what three runtimes must not have.
    assert(*fold_outputs({{1.0}, {3.0}, {5.0}}, OutputMergeTransformation::Join, 3)
           == Vector({3.0}));
    assert(*fold_outputs({{5.0}, {3.0}, {1.0}}, OutputMergeTransformation::Join, 3)
           == Vector({3.0}));
    assert(*fold_outputs({{3.0}, {5.0}, {1.0}}, OutputMergeTransformation::Join, 3)
           == Vector({3.0}));
    // Unbounded, join is still the plain maximum.
    assert(*fold_outputs({{5.0}, {3.0}, {1.0}}, OutputMergeTransformation::Join)
           == Vector({5.0}));

    // Conversion from the engine's doubles is by rounding, not truncation: a
    // cell an arbiter scaled to just under its integer must not fold a rung
    // lower on one runtime than on another that accumulated the scaling
    // differently. Negatives and NaN floor at the chain bottom.
    const std::vector<Vector> scaled{{2.9999999996}, {3.0}};
    assert(*fold_outputs(scaled, OutputMergeTransformation::Meet, 4) == Vector({3.0}));
    const std::vector<Vector> degenerate{{-1.0}, {std::nan("")}, {2.0}};
    assert(*fold_outputs(degenerate, OutputMergeTransformation::Join, 4) == Vector({2.0}));
    assert(*fold_outputs(degenerate, OutputMergeTransformation::Meet, 4) == Vector({0.0}));
  }

  {
    PerceptionEngine pe;
    SourceConfig src;
    src.kind = "test";
    src.name = "source";
    src.region = {4, 2};
    src.inputs = {{0.2, 0.8}};
    auto added = pe.add_source(src);
    auto assembled = pe.assemble_vector();
    assert(assembled[4] == 0.2);
    assert(assembled[5] == 0.8);
    pe.remove_source(added.id);
  }

  {
    PerceptionEngine pe;
    SourceConfig sensor;
    sensor.kind = "sensor";
    sensor.id = "stable-source-id";
    sensor.name = "localai/rag_retrieval";
    sensor.sensorId = "localai_rag_retrieval";
    sensor.region = {52, 4};
    sensor.ttlMs = 30000;
    auto added = pe.add_source(sensor);
    assert(added.id == "stable-source-id");
    assert(pe.update_sensor_value("localai_rag_retrieval", {0.4, 0.8, 0.0, 0.0}));
    auto assembled = pe.assemble_vector();
    assert(assembled[52] == 0.4);
    assert(assembled[53] == 0.8);
  }

  // ── reset validates activity, it does not assign it ────────────────────────
  //
  // RealityEngine_CPP#41 / RealityEngine_CI#163 point 3. reset() used to force
  // `active = true` on every test source and leave every other kind alone, so a
  // sensor whose TTL had expired before the reset was still reported active
  // after it. `active` is on the byte-compared source payload, so the reported
  // state has to be recomputed from the rules for each kind against the run
  // state the reset just cleared.
  verify_reset_validates_sensor_activity();
  verify_reset_validates_test_and_simulated_activity();
  verify_reset_is_membership_neutral();
  verify_only_ingress_originates_sensor_activity();
  verify_sensor_can_be_paused();
  verify_sensor_value_earns_activity();
  verify_stt_incumbent_source();
  verify_osre_fold_operator();

  // ── activity expires continuously, not only at reset ───────────────────────
  //
  // RealityEngine_CI#175. Every read reports stored AND validated, so a sensor
  // whose TTL lapses between two resets reads inactive at the next read rather
  // than staying advertised as live until something happens to reset it.
  verify_serialization_reports_stored_and_validated();
  verify_state_reports_expiry_without_a_reset();
  verify_exhausted_test_source_serializes_inactive();

  {
    Vector cells{0.0, 1.0, 2.0, 3.0, 0.0, 1.0, 2.0, 3.0, 2.0};
    auto packed = pack_cells(cells, 2);
    assert(packed.size() == 3);
    assert(packed[0] == 0x1B);
    assert(unpack_cells(packed, cells.size(), 2) == cells);
    assert(encode_packed_base64({0.0, 1.0, 2.0, 3.0}, 2) == "Gw==");

    auto footprint = storage_footprint(4128, 2);
    assert(footprint.float64Bytes == 33024);
    assert(footprint.packedBytes == 1032);
    assert(footprint.shrinkFactor == 32.0);

    bool rejected = false;
    try {
      (void)pack_cells({4.0}, 2);
    } catch (const std::range_error&) {
      rejected = true;
    }
    assert(rejected);
  }

  {
    const std::string raw = R"({
      "version": "1.0.0",
      "machine": {
        "name": "Packed Mapping",
        "description": "bitsPerElement loader test",
        "perceptualMapping": {
          "input": {"offset": 0, "length": 2},
          "output": {"offset": 2, "length": 4},
          "bitsPerElement": 2
        },
        "sequences": []
      }
    })";
    Machine m = load_machine_from_json_string(raw, "machine-packed");
    assert(m.perceptualMapping.has_value());
    assert(m.perceptualMapping->bitsPerElement.has_value());
    assert(*m.perceptualMapping->bitsPerElement == 2);
    Json mapping = to_json(*m.perceptualMapping);
    assert(mapping.at("bitsPerElement").as_number() == 2.0);
  }

  {
    // Trajectory histories — SURFACE_SPEC.md, "Trajectory histories".
    //
    // ISRE(n) is what the corpus was presented with, OSRE(n) what it produced.
    // A machine at input [0,1] output [20,1] firing 1.0 gives a step whose ISRE
    // carries the pushed input and whose OSRE carries the output cell — which
    // is the whole shape of the claim, at one machine.
    PerceptualSpaceRuntime sim(32);
    sim.add_machine(make_output_machine("machine-traj", 1.0));

    Vector input(32, 0.0);
    input[0] = 1.0;
    sim.process_immediate(input);

    auto isre = sim.isre_history();
    auto osre = sim.osre_history();
    assert(isre.size() == 1);
    assert(osre.size() == 1);

    // ISRE is the space as presented: the pushed input, before the corpus ran.
    assert(isre[0].stepNumber == 0);
    assert(isre[0].length == 32);
    assert(isre[0].nonZero.size() == 1);
    assert(isre[0].nonZero[0].index == 0);
    assert(isre[0].nonZero[0].value == 1.0);

    // OSRE is what the corpus produced: the output cell, not the input it read.
    assert(osre[0].stepNumber == 0);
    assert(osre[0].nonZero.size() == 1);
    assert(osre[0].nonZero[0].index == 20);
    assert(osre[0].nonZero[0].value == 1.0);

    // Ascending stepNumber — these are compared by index across engines, so a
    // newest-first history would report every step as the first divergence.
    sim.process_immediate(input);
    assert(sim.isre_history().size() == 2);
    assert(sim.isre_history()[0].stepNumber == 0);
    assert(sim.isre_history()[1].stepNumber == 1);

    // ISRE records what was presented, not what the engine remembered.
    // process_immediate replaces the space with the pushed vector, so the
    // second step's ISRE carries the input alone — the first step's output at
    // cell 20 is gone. The arbitration feedback that makes ISRE(n) differ from
    // ISRESeed(n) travels back through the Perception Engine, which reads the
    // output regions and assembles them into the next push. Asserting the
    // feedback here would be asserting a loop this object does not close.
    const TrajectoryEntry second = sim.isre_history()[1];
    assert(second.nonZero.size() == 1);
    assert(second.nonZero[0].index == 0);

    Json entry = to_json(osre[0]);
    assert(entry.at("stepNumber").as_number() == 0.0);
    assert(entry.at("length").as_number() == 32.0);
    const Json& cells = entry.at("nonZero");
    assert(cells.array().size() == 1);
    assert(cells.array()[0].at("index").as_number() == 20.0);

    sim.reset();
    assert(sim.isre_history().empty());
    assert(sim.osre_history().empty());

    // stepNumber restarts with the history. It used to keep counting while the
    // history was cleared, so a reset engine's first entry was stepNumber 2
    // here and 0 on LSP — and these histories are compared by stepNumber.
    sim.process_immediate(input);
    assert(sim.isre_history().size() == 1);
    assert(sim.isre_history()[0].stepNumber == 0);
    assert(sim.osre_history()[0].stepNumber == 0);
  }

  {
    // ── A transition reports the fold as well as the arbiter's pick ──────────
    //
    // Two different things can be said about a machine that completed several
    // Reality Events: which member the arbiter presents as representative, and
    // what the collection folds to. The step already says both, as
    // `outputVector` and `mergedOutputVector`. The single-machine transition
    // routes said only the first, so a caller of POST /api/machines/:id/process
    // could not obtain what the machine presents — on a surface where no step
    // result exists to consult instead — while the pick carried `combinedFrom`
    // and `sources` metadata describing a combination it was not
    // (RealityEngine_CI#418).
    //
    // Measured on localai/session_rag_context before the fix: the route
    // reported [0,0,1,0] while the step wrote [1,1,1,0] for the same machine on
    // the same stimulus.
    Machine m = make_multi_sequence_machine("machine-both", {
        {"a-seq", Vector{1.0, 0.0}},
        {"b-seq", Vector{0.0, 1.0}},
    }, 20, 2);

    auto r = m.process_input(Vector{1.0});
    assert(r.machineOutput.has_value());
    assert(r.mergedOutput.has_value());

    // The pick is one member; the fold is the combination. They must differ
    // here, or this fixture is not exercising the distinction at all.
    assert((*r.mergedOutput == Vector{1.0, 1.0}));
    assert(r.machineOutput->vector != *r.mergedOutput);

    // The metadata describes the fold's inputs, and now sits beside a value
    // that is actually the fold.
    assert(r.machineOutput->metadata.at("combinedFrom").as_number() == 2.0);

    // The pick's metadata is exactly these three keys on every runtime,
    // voters and followers alike (owner ruling on RealityEngine_Scala#248,
    // 2026-12-03; SURFACE_SPEC "A combined machine output reports both where
    // it came from and what it is"). The machine-output parity stage compares
    // it field by field, so a key added here fails it on every runtime.
    {
      std::set<std::string> keys;
      for (const auto& [k, _] : r.machineOutput->metadata) keys.insert(k);
      assert((keys == std::set<std::string>{"arbiter", "combinedFrom", "sources"}));
    }

    // Owner ruling 2026-12-20 (RealityEngine_Machines#164 Reading 2):
    // machineOutput carries the full set of asserting members in canonical fold
    // order, without adding keys to metadata.
    assert(r.machineOutput->assertedOutputs.size() == 2);
    assert((r.machineOutput->assertedOutputs[0].vector == Vector{1.0, 0.0}));
    assert((r.machineOutput->assertedOutputs[1].vector == Vector{0.0, 1.0}));
    {
      Json moJson = to_json(*r.machineOutput);
      const auto& ao = moJson.at("assertedOutputs").array();
      assert(ao.size() == 2);
      assert(ao[0].at("outputVectorId").as_string() == r.machineOutput->assertedOutputs[0].outputVectorId);
      assert(ao[1].at("outputVectorId").as_string() == r.machineOutput->assertedOutputs[1].outputVectorId);
    }

    // A single contributor folds to itself, so the two agree — the case that
    // would hide a broken fold if it were the only one tested.
    Machine solo = make_multi_sequence_machine("machine-solo-fold", {
        {"only-seq", Vector{1.0, 0.0}},
    }, 20, 2);
    auto s = solo.process_input(Vector{1.0});
    assert(s.mergedOutput.has_value());
    assert(s.machineOutput->vector == *s.mergedOutput);

    // A refusing fold presents nothing and KEEPS the pick. The sequences did
    // complete, and the pick is the evidence they did — which is why this is an
    // added field rather than a redefinition of machineOutput. Redefining it
    // would have deleted the only record that a refusing machine fired, and it
    // is what verify_fold_refusal_contributes_nothing already asserts one layer
    // up (FOLD_PLACEMENT.md 2; #158).
    Machine refuse = make_multi_sequence_machine("machine-refuse-fold", {
        {"a-seq", Vector{1.0, 0.0}},
        {"b-seq", Vector{0.0, 1.0}},
    }, 20, 2);
    refuse.outputMergeTransformation = OutputMergeTransformation::StrongDisjunction;
    auto rf = refuse.process_input(Vector{1.0});
    assert(!rf.mergedOutput.has_value());
    assert(rf.machineOutput.has_value());

    // Declaring the chain top makes the same machine fold normally, which is
    // what confirms the refusal was about k and not about the machine.
    refuse.perceptualMapping->outputAlphabetTop = 1;
    auto declared = refuse.process_input(Vector{1.0});
    assert(declared.mergedOutput.has_value());

    // Null, never an empty array: an absent fold is the machine presenting
    // nothing, and [] would read as a machine that presented zeros.
    assert(to_json(rf).at("mergedOutput").is_null());
    assert(to_json(r).at("mergedOutput").is_array());
  }

  {
    // ── The perceptual space is read-only downward ───────────────────────────
    //
    // SURFACE_SPEC, "PUT /api/config/dimension is read-only downward". The floor
    // is max(required_dimension, current width): a request below what the
    // resident corpus needs, and equally one below the width already held, are
    // both refused without mutating.
    //
    // The route previously assigned a server-side seed member that nothing reads
    // for the space, and answered success: true. A caller could not tell that
    // from a write that took effect — the same shape as reporting a launch seed
    // where a runtime fact was asked for (RealityEngine_CI#425, #364).
    PerceptualSpaceRuntime sim(64);
    Machine m("Width Probe", "", ArbiterRule::Passthrough,
              PerceptualMapping{RegionMapping{0, 4}, RegionMapping{100, 4}},
              "machine-width-probe");
    sim.add_machine(m);

    // add_machine already grew the space to fit the mapping, so the requirement
    // and the width coincide here — which is the ordinary steady state.
    assert(sim.required_dimension() == 104);
    assert(sim.dimension() == 104);

    // Below the corpus requirement: refused, nothing moves.
    assert(!sim.widen_to(64));
    assert(sim.dimension() == 104);
    assert(!sim.widen_to(103));
    assert(sim.dimension() == 104);

    // Equal to the current width is not a widening, but it is not a lowering
    // either, and it must not be refused — a caller re-asserting the width it
    // already has has asked for nothing impossible.
    assert(sim.widen_to(104));
    assert(sim.dimension() == 104);

    // Above: applied.
    assert(sim.widen_to(512));
    assert(sim.dimension() == 512);

    // Below the width now held but ABOVE the corpus requirement. This is the
    // case that makes the floor max() rather than the requirement alone: it
    // violates no corpus constraint, so a requirement-only check would accept it
    // and answer success while the space stayed at 512.
    assert(sim.required_dimension() == 104);
    assert(!sim.widen_to(256));
    assert(sim.dimension() == 512);

    // A machine mapped beyond the current width raises the requirement, and the
    // floor follows it rather than being captured at construction.
    Machine far("Far Probe", "", ArbiterRule::Passthrough,
                PerceptualMapping{RegionMapping{2000, 4}, RegionMapping{3000, 4}},
                "machine-far-probe");
    sim.add_machine(far);
    assert(sim.required_dimension() == 3004);
    assert(sim.dimension() >= 3004);
    assert(!sim.widen_to(512));
    assert(sim.dimension() >= 3004);
  }

  {
    // ── POST /api/machines accepts the schema its own document declares ──────
    //
    // Two shapes, disambiguated by an object-valued `machine` key: the corpus
    // file envelope `{version, machine}`, and the bare Machine object — which
    // is what docs/openapi/*-re.yaml declares for this route.
    //
    // The bare shape was refused in the worst available way. `root.at("machine")`
    // returns the static null Value rather than throwing, so every field fell to
    // its default and the route answered 200 with a machine named "unnamed"
    // carrying nothing. Measured before the fix, counting residency either side
    // of the post: `200, name='unnamed', seqs=0, resident 1 -> 1`. The caller was
    // told a machine was created and had none (RealityEngine_CI#419).
    //
    // The rule is LSP's (src/loader.lisp:248), which had it right; this adopts
    // the existing correct implementation rather than inventing a third reading.
    const std::string machineBody = R"({
      "name": "Shape Fixture",
      "description": "either-shape acceptance",
      "arbiterRule": "PASSTHROUGH",
      "perceptualMapping": {"input": {"offset": 0, "length": 2},
                            "output": {"offset": 8, "length": 2}},
      "sequences": [{"id": "seq-shape", "name": "Shape Seq",
                     "events": [{"id": "v1", "name": "A", "isInitial": true,
                                 "elements": [{"value": 1}, {"value": 0}]}]}]
    })";

    // The bare object — the declared schema. Every field must survive, which is
    // the half that silently did not: a name defaulting to "unnamed" and zero
    // sequences is exactly what this looked like when it was broken.
    Machine bare = load_machine_from_json_string(machineBody, "machine-bare");
    assert(bare.name == "Shape Fixture");
    assert(bare.sequence_count() == 1);
    // The Reality Event itself, not just its sequence. The fixture spelled the
    // list `vectors` after the #220 rename moved it to `events`, so the sequence
    // loaded empty and every assertion above still passed.
    assert(bare.all_sequences().front().all_vectors().size() == 1);
    assert(bare.perceptualMapping.has_value());
    assert(bare.perceptualMapping->input.offset == 0);

    // The corpus file envelope, carrying the same machine.
    Machine enveloped = load_machine_from_json_string(
        R"({"version": "1.0.0", "machine": )" + machineBody + "}", "machine-env");
    assert(enveloped.name == bare.name);
    assert(enveloped.sequence_count() == bare.sequence_count());
    assert(enveloped.perceptualMapping->input.offset == bare.perceptualMapping->input.offset);

    // Version belongs to the envelope and stays required and validated there —
    // every corpus file carries it, and loosening that would let a file of the
    // wrong major version load silently.
    bool refused = false;
    try {
      load_machine_from_json_string(R"({"machine": {"name": "No Version"}})");
    } catch (const std::exception&) { refused = true; }
    assert(refused);

    refused = false;
    try {
      load_machine_from_json_string(
          R"({"version": "9.0.0", "machine": {"name": "Wrong Major"}})");
    } catch (const std::exception&) { refused = true; }
    assert(refused);

    // The bare Machine schema does not declare `version`, so its absence is not
    // an error for that shape — but a version a caller does supply is still
    // checked, rather than ignored because of which shape it arrived in.
    refused = false;
    try {
      load_machine_from_json_string(R"({"name": "Bare Wrong Major", "version": "9.0.0"})");
    } catch (const std::exception&) { refused = true; }
    assert(refused);
  }

  {
    // ── The per-machine process routes drive the RUNNING machine ────────────
    //
    // RealityEngine_CI#254 established that the machines which RUN are the
    // runtime's, and fixed POST /api/engine/process. The five per-machine
    // routes were left calling process_input on the server's machine registry,
    // whose
    // copies carry transitionsInhibited, so each returned the shape of a
    // machine that matched nothing: 200, `sequenceResults: {}`,
    // `totalInputs: 0`. That is not a shape a caller can tell from a universe
    // in which nothing fired, which is why it survived — measured live, every
    // C++ machine answered that way at every offset while LSP and Scala
    // returned three sequence results for the same call.
    //
    // These check the runtime entry points the routes now use. The route
    // wiring itself is checked in tests/e2e_services.sh, against a server.
    PerceptualSpaceRuntime sim(32);
    sim.add_machine(make_rs_like_machine());
    const std::string id = "machine-test";
    const Vector fires{1.0, 0.0};

    // A machine the runtime does not hold is nullopt, never an empty
    // transition — the route needs to answer 404, and an empty transition is
    // exactly the shape this whole defect wore.
    assert(!sim.process_machine("machine-absent", fires).has_value());
    assert(!sim.whatif_machine("machine-absent", fires).has_value());

    // The running machine transitions. `totalInputs` is the field that read 0
    // on every call for as long as anyone had looked.
    auto ran = sim.process_machine(id, fires);
    assert(ran.has_value());
    assert(ran->arbiterMetadata.totalInputs == 1);
    assert(ran->sequenceResults.size() == 1);

    // What-if evaluates and persists nothing. Both halves matter: a copy of an
    // inhibited machine is still inhibited, so the copy answered "nothing"
    // while looking like a well-formed reply.
    const std::string before = json::stringify(sim.running_machine(id)->to_json(true));
    auto asked = sim.whatif_machine(id, fires);
    assert(asked.has_value());
    assert(asked->sequenceResults.size() == 1);
    assert(json::stringify(sim.running_machine(id)->to_json(true)) == before);
  }

  {
    // The fold's move into the machine's atomic step.
    verify_single_contributor_is_byte_identical();
    verify_governance_join();
    verify_event_bus_fires_for_every_contributor();
    verify_fold_refusal_contributes_nothing();
    verify_refusal_still_fires_the_event_bus();
  }

  {
    // #182: non-object `machine` field or non-object root must be refused instead
    // of silently constructing an "unnamed" machine.
    bool threwNonObjectMachine = false;
    try {
      (void)load_machine_from_json_string(R"({"version":"1.0.0","machine":7})", "machine-x");
    } catch (const std::exception&) {
      threwNonObjectMachine = true;
    }
    assert(threwNonObjectMachine);

    bool threwNonObjectRoot = false;
    try {
      (void)load_machine_from_json_string("42", "machine-y");
    } catch (const std::exception&) {
      threwNonObjectRoot = true;
    }
    assert(threwNonObjectRoot);

    // #205: PerceptionMapper constructed with the grown runtime dimension must
    // resolve short/empty universal vectors without throwing out_of_range.
    PerceptualSpaceRuntime grown(32);
    Machine far = make_rs_like_machine();
    far.id = "machine-far";
    far.perceptualMapping = PerceptualMapping{RegionMapping{100, 2}, RegionMapping{104, 1}};
    grown.add_machine(far);
    assert(grown.dimension() >= 105);
    std::map<std::string, Machine> reg{{far.id, far}};
    PerceptionMapper resolver(grown.dimension());
    Json diag = resolver.diagnostic_mapping(Vector{}, reg);
    assert(diag.at("universalSpace").at("dimension").as_number() >= 105);
    assert(diag.at("machineMappings").array().size() == 1);
  }

  {
    // #235: single-buffer JSON serializer keeps exact ECMA-262 Number::toString
    // parity (CI#91), fast-path integers, escaping, and stringify_into semantics.
    assert(json::format_double(0.0) == "0");
    assert(json::format_double(-0.0) == "0");
    assert(json::format_double(1.0) == "1");
    assert(json::format_double(-1.0) == "-1");
    assert(json::format_double(1234567.0) == "1234567");
    assert(json::format_double(-9007199254740991.0) == "-9007199254740991");
    assert(json::format_double(9007199254740992.0) == "9007199254740992");
    assert(json::format_double(0.5) == "0.5");
    assert(json::format_double(0.1) == "0.1");
    assert(json::format_double(3.141592653589793) == "3.141592653589793");
    assert(json::format_double(1e-6) == "0.000001");
    assert(json::format_double(1e-7) == "1e-7");
    assert(json::format_double(1e20) == "100000000000000000000");
    assert(json::format_double(1e21) == "1e+21");
    assert(json::format_double(-1e21) == "-1e+21");
    assert(json::format_double(std::numeric_limits<double>::quiet_NaN()) == "null");
    assert(json::format_double(std::numeric_limits<double>::infinity()) == "null");
    assert(json::format_double(-std::numeric_limits<double>::infinity()) == "null");

    const std::string ctrl(1, '\x07');
    assert(json::escape("plain-ascii") == "plain-ascii");
    assert(json::escape("a\"b\\c\nd\te\bf\fg\rh" + ctrl) == "a\\\"b\\\\c\\nd\\te\\bf\\fg\\rh\\u0007");

    Json sample = Json::Object{
      {"arr", Json::Array{0.0, 1.0, -1.0, 0.25, 1e-7, true, false, nullptr}},
      {"msg", "line1\n\"quoted\"\\tail"},
      {"nested", Json::Object{{"k", "v"}}}
    };
    std::string buf = "prefix:";
    json::stringify_into(sample, buf);
    const std::string rendered = json::stringify(sample);
    assert(buf == "prefix:" + rendered);
    assert(rendered == R"({"arr":[0,1,-1,0.25,1e-7,true,false,null],"msg":"line1\n\"quoted\"\\tail","nested":{"k":"v"}})");
    assert(json::stringify(json::parse(rendered)) == rendered);
  }

  std::cout << "RealityEngine_CPP smoke tests passed\n";
  return 0;
}
