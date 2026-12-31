#pragma once
#include "reality/arbiter.hpp"

#include "reality/json.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace reality {

using Vector = std::vector<double>;
using Json = json::Value;

long long now_ms();
// A bare time-ordered (version 7) UUID; make_id prefixes one with its kind.
std::string make_uuid();
std::string make_id(const std::string& prefix);

enum class ComparatorType { Equals, Threshold, Pattern, Custom, Gte };
enum class VectorState { Active, Inactive };
enum class ArbiterRule { And, Or, Passthrough };
// How a machine folds its collection of potential outputs into the single
// output presented to the Perception Engine.
//
// At the completion boundary of the atomic matching action a machine holds one
// potential output per completed Reality Event. Presenting that collection is
// the Reality Engine's job and the last thing it does in the step; this names
// the deterministic elementwise transformation used to combine them.
//
// Declared per machine (`outputMergeTransformation`, default "or") so it is
// available when the machine is interned, and mutable between steps at runtime.
// It is a training variable, which is why it belongs to the machine rather than
// to a deployment.
//
// The first five are Boolean n-input gates over {0,1}. The remaining five are
// multi-valued: they operate on an ordered chain {0..k} and are the fold a
// machine whose cells carry a severity ladder actually needs. Folding such a
// machine with a Boolean gate destroys the ladder — FallDetection ranges over
// {0,1,2,3,4} and every Boolean gate collapses that to 0 or 1
// (RealityEngine_CI#158).
//
// Meet/Join are the lattice operations, StrongDisjunction/StrongConjunction the
// Łukasiewicz ⊕/⊙, and DiscreteMedian the majority-consensus filter. All five
// are closed over the chain, symmetric, and deterministic; Meet, Join and
// DiscreteMedian additionally return one of their contributors and are
// idempotent. The Łukasiewicz pair is deliberately NOT idempotent — x ⊕ x
// saturates and x ⊙ x extinguishes, which is the point of them. Verified by
// exhaustion in RealityEngine_CI/scripts/experiment-mv-transforms.py, which is
// the specification all three runtimes implement against.
enum class OutputMergeTransformation {
  Or, And, Xor, Nor, Nand,
  Meet, Join, StrongConjunction, StrongDisjunction, DiscreteMedian
};
enum class SimPattern { Sine, Sawtooth, Square, LinearRamp, RandomWalk, Constant, GaussianNoise, Binary };
enum class MatchAlgorithm { Gte, Equals };

std::string to_string(ComparatorType t);
std::string to_string(ArbiterRule r);
std::string to_string(SimPattern p);
std::string to_string(MatchAlgorithm a);
ComparatorType comparator_from_string(const std::string& s);
// A comparator name read when a machine is interned (SURFACE_SPEC 1.6.0, "The
// comparator names, and what a load does with any other"): the four
// implemented names and custom as comparator_from_string reads them, and any
// other name as Gte. It never throws; the load warns instead
// (comparator_warnings).
ComparatorType comparator_from_declared(const std::string& s);
ArbiterRule arbiter_from_string(const std::string& s);
std::string to_string(OutputMergeTransformation t);
OutputMergeTransformation output_merge_from_string(const std::string& s);
// There is no safe default, so there is no default: the two Łukasiewicz
// transformations REFUSE to fold when k is absent, presenting nothing.
//
// A Boolean-chain fallback (k = 1) was tried first and is unsound in both
// directions. ⊕ is min(k, Σx), which clamps: FallDetection's severity ladder
// [0,1,2,3,4,4,0] folds to 1, silently reintroducing the flattening this whole
// vocabulary exists to prevent — through the parameter instead of the gate.
// ⊙ is max(0, Σx − k(n−1)), which does NOT clamp: its closure bound holds only
// while every x_i ≤ k, so the same ladder at k = 1 yields 8, outside the chain
// {0,1} and outside the machine's own alphabet {0..4}. Smallest witness:
// k = 1 over [2,2] gives 3.
//
// So a degenerate fallback either clamps its inputs first, destroying the
// alphabet silently, or does not, violating the closure the ontology asserts.
// Refusing is the only option that neither lies nor fabricates.
//
// This is defence in depth, not the primary guard. A machine should be stopped
// from selecting ⊕/⊙ without a declared alphabet top at the point it is
// configured — the loader and PUT /api/machines/:id/output-merge — so the fold
// never meets the case. It is handled here because a fold that silently did
// something plausible would be undiscoverable.
inline constexpr bool kRefuseChainFoldWithoutTop = true;

// Fold a machine's collection of potential outputs elementwise under `t`.
// Empty collection yields nullopt: a machine that completed no Reality Event
// presents no output, which is different from presenting a zero vector.
//
// `chainTop` is the k of the multi-valued chain {0..k}. It is an explicit
// parameter because k belongs to the machine's alphabet, not to the fold:
//   - Or/And/Xor/Nor/Nand and Meet/DiscreteMedian ignore it entirely;
//   - Join uses it only for an early exit, and is total without it;
//   - StrongConjunction/StrongDisjunction genuinely need it, and REFUSE —
//     returning nullopt, presenting nothing — when it is absent. See
//     kRefuseChainFoldWithoutTop for why no fallback value is sound.
//
// `alphabet` is the machine's output alphabet as a chain (every value of its
// outputEvents vectors, 0 included, ascending). With one, each contributed
// cell is read as its nearest member, a tie going to the larger; without one,
// as the nearest integer (RealityEngine_CI docs/FOLD_PLACEMENT.md,
// RealityEngine_Machines#503).
std::optional<Vector> fold_outputs(const std::vector<Vector>& outputs,
                                   OutputMergeTransformation t,
                                   std::optional<int> chainTop = std::nullopt,
                                   const std::vector<double>* alphabet = nullptr);
// A machine's declared fold operator applied over [0..1] to a source value `s`
// and the OSRE value `o` (ARBITER_CONTRACT.md §4.4b). Unknown names fold as the
// default, `or`.
double fold_unit_interval(const std::string& transformation, double s, double o);
SimPattern sim_pattern_from_string(const std::string& s);
MatchAlgorithm match_algorithm_from_string(const std::string& s);

struct RegionMapping {
  int offset = 0;
  int length = 0;
};

struct PerceptualMapping {
  RegionMapping input;
  RegionMapping output;
  // Option A1 narrow-cell declaration.  Internal engine cells remain
  // double-valued; API compact mode uses this for packed wire payloads.
  std::optional<int> bitsPerElement = std::nullopt;
  // The top of the machine's output alphabet — k, the chain the multi-valued
  // transformations fold over. Distinct from bitsPerElement, which states the
  // representable range and not the alphabet: FallDetection ranges over {0..4}
  // while declaring 4 bits, so k derived from bitsPerElement would be 15 and put
  // strong-disjunction at 14, outside the alphabet entirely
  // (RealityEngine_CI#158). strong-conjunction and strong-disjunction are
  // undefined without it and refuse rather than guess; every other
  // transformation ignores it.
  std::optional<int> outputAlphabetTop = std::nullopt;
  // How a fold reads a contribution (RealityEngine_CI docs/FOLD_PLACEMENT.md,
  // "How a contribution is read"): "alphabet" (the default) or "binary".
  // Held only when declared, so the view reports it only then.
  std::optional<std::string> outputCellRead = std::nullopt;
};

// The binary read is declared: every contribution reads 0 when below 0.5,
// else 1, before any fold, Boolean gates included.
bool binary_read(const PerceptualMapping& m);
// Each contribution under the binary read: 0 when x < 0.5, else 1. The
// comparison is strict, so 0.5 reads 1; NaN reads the don't-care -1 (owner,
// 2026-12-14).
std::vector<Vector> binary_cells(const std::vector<Vector>& outputs);
// The fold under the binary read: each cell folded over the contributions that
// do not read -1 (a don't-care abstains), and 0 where every one abstains: -1
// is a reading, never a value, since it is in no output alphabet.
std::optional<Vector> binary_fold(const std::vector<Vector>& outputs,
                                  OutputMergeTransformation t,
                                  std::optional<int> chainTop);
// The load's comparator warnings for a machine object: one line per distinct
// (field, name) that is not one of the four implemented comparators,
// matchAlgorithm first, then comparatorType names sorted.
std::vector<std::string> comparator_warnings(const std::string& machineName, const Json& m);

struct StorageFootprint {
  size_t float64Bytes = 0;
  size_t packedBytes = 0;
  double shrinkFactor = 0.0;
};

// The element value that stands for "any value" (SURFACE_SPEC "A machine's
// alphabets", RealityEngine_CI#1029): not a letter of the input alphabet.
constexpr double kDontCareSymbol = -1.0;

struct VectorElement {
  double value = 0.0;
  std::optional<ComparatorType> comparatorType;
  std::optional<double> threshold;
  // {"value": -1}: accepts every input cell, decided before any comparator.
  bool dontCare = false;
};

struct MatchResult {
  bool matched = false;
  double score = 0.0;
  std::map<std::string, Json> metadata;
};

struct AssertedOutputMember {
  std::string outputVectorId;
  Vector vector;
  std::vector<std::string> provenance;
};

struct OutputVector {
  std::string id;
  Vector vector;
  std::map<std::string, Json> metadata;
  long long timestamp = 0;
  // Ordered vector IDs whose matches led to this output — populated by the
  // engine, not the source JSON.  Mirrors `OutputVector.provenance` in the
  // TypeScript runtime so listeners get the same evidence chain on both
  // sides.  Empty when the asserter was an isInitial vector emitting on
  // first match (chain is just [vector.id]).
  std::vector<std::string> provenance;
  // Non-empty on combined `machineOutput` values: every asserting member's
  // corpus outputVectorId, vector, and provenance in canonical fold order
  // (owner ruling 2026-12-20, RealityEngine_Machines#164 Reading 2).
  std::vector<AssertedOutputMember> assertedOutputs;
};

struct EngineProcessOutput {
  OutputVector machineOutput;
  std::optional<Vector> mergedOutput;
};

struct SequenceResult {
  std::vector<std::string> matchedVectors;
  std::vector<std::string> activatedVectors;
  std::vector<OutputVector> assertedOutputs;
};

struct ArbiterMetadata {
  std::string rule;
  int totalInputs = 0;
  int sequencesWithOutput = 0;
  bool shouldOutput = false;
};

struct MachineTransitionResult {
  Vector inputVector;
  long long timestamp = 0;
  std::map<std::string, SequenceResult> sequenceResults;
  std::optional<OutputVector> machineOutput;
  ArbiterMetadata arbiterMetadata;
  // The asserted outputs folded by the machine's declared transformation —
  // what the machine PRESENTS, as distinct from `machineOutput`, which is the
  // arbiter's representative member.
  //
  // The step already reports both, as `mergedOutputVector` and `outputVector`
  // on machineResults. The single-machine transition routes reported only the
  // pick, so a caller of POST /api/machines/:id/process could not obtain what
  // the machine presents, on a surface with no step result to consult instead —
  // while the pick carried `combinedFrom` and `sources` metadata describing a
  // combination it was not (RealityEngine_CI#418).
  //
  // nullopt when the fold refuses: the Łukasiewicz pair without a declared
  // chain top presents nothing rather than guessing a chain. `machineOutput`
  // survives that, because the sequences did complete and the pick is the
  // evidence they did — which is why this is an added field and not a
  // redefinition of the existing one.
  std::optional<Vector> mergedOutput;
};

class RealityEvent {
public:
  std::string id;
  std::vector<VectorElement> elements;
  bool isInitial = false;
  ComparatorType matchAlgorithm = ComparatorType::Gte;
  std::map<std::string, Json> metadata;
  // `latchedOutput` as this final event declares it, unset when it does not
  // (SURFACE_SPEC "Latched and single-shot outputs", 1.6.3).
  std::optional<bool> latchedOutput;

  RealityEvent() = default;
  RealityEvent(std::vector<VectorElement> elems, bool initial, std::string vectorId = make_id("vector"));

  bool is_active() const;
  // Activate with an optional predecessor chain so downstream outputs can
  // carry the full evidence trail.  Empty chain = activated as an initial
  // vector (provenance starts at this.id).
  void set_active(const std::vector<std::string>& predecessorChain = {});
  void clear_active();
  // Full ordered chain that would justify this vector's next emitted output:
  // predecessorChain + [this.id].  Used by CriticalEventSequence to thread
  // provenance into successor activations.
  std::vector<std::string> provenance_chain() const;
  bool was_just_matched() const;
  void set_was_just_matched();
  void clear_was_just_matched();
  void add_next_vector(const std::string& vectorId);
  void add_output_vector(OutputVector ov);
  const std::vector<std::string>& next_vector_ids() const;
  const std::vector<OutputVector>& output_vectors() const;
  MatchResult match(const Vector& input, std::optional<ComparatorType> overrideType = std::nullopt) const;
  struct Transition {
    bool matched = false;
    std::vector<std::string> nextVectorIds;
    std::vector<OutputVector> outputVectors;
    MatchResult matchResult;
    // Full evidence chain through this match — predecessor chain + this.id.
    // Forwarded by CriticalEventSequence::transition to every successor it
    // activates so the chain extends until the terminal output fires.
    std::vector<std::string> provenanceChain;
  };
  Transition transition(const Vector& input, std::optional<ComparatorType> overrideType = std::nullopt);
  Json to_json() const;

private:
  VectorState state = VectorState::Inactive;
  std::vector<std::string> nextVectorIds;
  std::vector<OutputVector> outputVectors;
  bool justMatched = false;
  std::vector<std::string> predecessorChain;
};

class CriticalEventSequence {
public:
  std::string id;
  std::string name;
  std::map<std::string, Json> metadata;
  // Lifecycle metadata — schemaVersion/deprecatedAt/replacedBy mirror the
  // AI runtime fields parsed by MachineLoader from the top level of the
  // sequence JSON.  Listeners read deprecatedAt to surface stale CESs.
  std::string schemaVersion;
  std::string deprecatedAt;
  std::string replacedBy;
  // The `mutation-bus` interconnection this CES is bound to, or empty: a bound
  // CES reads that edge's busInputRegion and writes its busOutputRegion
  // instead of the machine's perceptualMapping (SURFACE_SPEC "Re-deployment",
  // RealityEngine_CI#972).
  std::string bus;
  // `latchedOutput` as this CES declares it, unset when it does not (1.6.3).
  std::optional<bool> latchedOutput;

  bool is_deprecated() const { return !deprecatedAt.empty(); }
  // Days elapsed since the sequence was deprecated (0 when not set or unparseable).
  long days_since_deprecation() const;

  explicit CriticalEventSequence(std::string sequenceName = "unnamed", std::string sequenceId = make_id("sequence"));
  void add_vector(const RealityEvent& vector);
  std::optional<RealityEvent*> get_vector(const std::string& vectorId);
  std::vector<RealityEvent*> active_vectors();
  std::vector<RealityEvent> all_vectors() const;
  // The events by id, without a copy: the K-line tracker reads the running
  // state each committed step (RealityEngine_CI#603).
  const std::map<std::string, RealityEvent>& event_map() const { return vectors; }
  // A restore re-establishes an event's state by id (RealityEngine_CI#287).
  RealityEvent* event_for_restore(const std::string& id) {
    auto it = vectors.find(id);
    return it == vectors.end() ? nullptr : &it->second;
  }
  std::map<std::string, RealityEvent>& events_for_restore() { return vectors; }
  // Ids of this sequence's Initial Reality Events, sorted by id.
  //
  // Public because `GET /api/machines` reports it on the *summary* form of a
  // sequence, not only the full one, and the summary is built from outside
  // this class. Mirrors Scala's `getInitialVectorIds`, which is likewise
  // sorted — an unsorted answer would present the same set three ways and no
  // comparison would find a majority (RealityEngine_CI#197).
  std::vector<std::string> initial_vector_ids() const;
  std::pair<bool, std::vector<std::string>> validate() const;
  SequenceResult transition(const Vector& input, std::optional<ComparatorType> overrideType = std::nullopt);
  void reset();
  Json to_json() const;

private:
  std::map<std::string, RealityEvent> vectors;
};

class OutputArbiter {
public:
  explicit OutputArbiter(ArbiterRule rule = ArbiterRule::Passthrough);
  ArbiterRule get_rule() const;
  void set_rule(ArbiterRule rule);
  struct Decision {
    bool shouldOutput = false;
    std::optional<OutputVector> machineOutput;
    ArbiterRule rule = ArbiterRule::Passthrough;
    int totalInputs = 0;
    int sequencesWithOutput = 0;
  };
  Decision arbitrate(const std::map<std::string, std::vector<OutputVector>>& sequenceOutputs, int totalSequences) const;

private:
  ArbiterRule rule;
};

class Machine {
public:
  std::string id;
  std::string name;
  std::string description;
  std::map<std::string, Json> metadata;
  std::optional<PerceptualMapping> perceptualMapping;
  ComparatorType matchAlgorithm = ComparatorType::Gte;
  OutputMergeTransformation outputMergeTransformation = OutputMergeTransformation::Or;
  // The output alphabet as a chain: every value of the outputEvents vectors,
  // 0 included, ascending. Read by the chain folds (fold_outputs).
  std::vector<double> outputAlphabet;
  // Machine registry copies do not perceive reality.
  //
  // add_machine stores every machine twice — once in the server's machine
  // registry, once in the spaceRuntime — and only the spaceRuntime's is stepped
  // by the PE->RE->PE path. Anything that stepped a machine registry copy
  // advanced a machine nothing else observes, forking the two permanently and
  // silently: the endpoint reported a transition that the running corpus never
  // made.
  //
  // Set on the machine registry copy only. process_input() then refuses to transition,
  // so the inhibition holds at one choke point rather than depending on every
  // present and future call site reaching for the spaceRuntime instead. A consumer
  // that wants activity is thereby forced to observe the machines actually in
  // action.
  bool transitionsInhibited = false;
  // Interlock on the knob above. Initialised LOCKED: the transformation is a
  // training variable, and a run that retunes one by accident is a run whose
  // results mean nothing. Changing it requires unlocking first, deliberately
  // and as a separate act.
  //
  // Runtime state, not a corpus property — a machine's declared transformation
  // travels with it, but whether this deployment is currently allowed to change
  // it does not.
  bool outputMergeLocked = true;
  // The corpus file this machine was loaded from, by file name
  // ("AGX001_aquaculture-water-quality-stability.json"), or empty for a machine
  // registered from a request body. Cloneability reads it (SURFACE_SPEC.md,
  // "Cloneable machines"): a document handoff names its source by file stem and
  // a bus edge its target by file name, and the machine id is a normalised
  // stem, so neither can be recovered from the id. Not serialised.
  std::string sourceFile;
  // Set on a clone only (SURFACE_SPEC.md, "POST /api/engine/clone/machine/
  // :machineId"): the template it was cloned from, the assetID it acts on and
  // the dispatch envelope that is its slot. Serialised only when set, so no
  // other machine grows a field on the compared /api/machines surfaces.
  std::optional<std::string> cloneOf;
  // The machine object as its corpus file or request body declared it, without
  // what ingestion assigns (no `id`): the input to the corpus fingerprint
  // `sha256/resident-declared-v1` (SURFACE_SPEC "Corpus fingerprint").
  Json declared = nullptr;
  std::string assetId;
  std::string envelopeId;
  // The machine's `mutation-bus` interconnections by id: (busInputRegion,
  // busOutputRegion). Its notification cell is the `notification` one's.
  std::map<std::string, std::pair<RegionMapping, RegionMapping>> buses;
  std::string notificationBus;
  // `latchedOutput` as the machine declares it, unset when it does not (1.6.3).
  std::optional<bool> latchedOutput;
  // Whether the output a final event presents is latched: the event's
  // declaration, else its CES's, else the machine's, else single-shot.
  bool output_latched(const std::string& sequenceId, const std::string& eventId) const;

  Machine(std::string machineName = "unnamed",
          std::string machineDescription = "",
          ArbiterRule arbiterRule = ArbiterRule::Passthrough,
          std::optional<PerceptualMapping> mapping = std::nullopt,
          std::string machineId = make_id("machine"));

  void add_sequence(const CriticalEventSequence& sequence);
  void remove_sequence(const std::string& sequenceId);
  std::vector<CriticalEventSequence> all_sequences() const;
  // The sequences by id, without a copy (RealityEngine_CI#603).
  const std::map<std::string, CriticalEventSequence>& sequence_map() const { return sequences; }
  std::map<std::string, CriticalEventSequence>& sequences_for_restore() { return sequences; }
  std::vector<std::string> sequence_ids() const;
  int sequence_count() const;
  int total_vector_count() const;
  ArbiterRule arbiter_rule() const;
  // A bus-bound CES transitions on its bus's input from BUSINPUTS (zeros when
  // absent), and its outputs are left out of the arbiter and the fold: the
  // step presents them on the bus's output region (#972).
  MachineTransitionResult process_input(const Vector& input, std::optional<ComparatorType> overrideType = std::nullopt,
                                        const std::map<std::string, Vector>* busInputs = nullptr);
  void reset();
  Json to_json(bool full = false) const;

private:
  std::map<std::string, CriticalEventSequence> sequences;
  OutputArbiter arbiter;
};

// Canonical ordering for machine collections, shared by every runtime.
//
// Machines and sequences are stored in maps keyed by id, and ids are generated
// per runtime — so iteration order differed between C++, LSP and Scala and the
// same corpus serialized to different bytes.  Ordering by content rather than
// by identity is what makes the comparison meaningful.
//
// Machines sort by (metadata.domain, name, id).  The trailing id keeps the
// order total when two machines share a domain and name, and metadata.domain is
// absent on a handful of corpus machines, which sort first under an empty key.
std::string machine_domain(const Machine& m);
bool machine_order_less(const Machine& a, const Machine& b);
// Machines from a map, in canonical order.
std::vector<Machine> machines_in_canonical_order(const std::map<std::string, Machine>& machines);

class PerceptualSpace {
public:
  explicit PerceptualSpace(int dimension = 0);
  int dimension() const;
  const Vector& vector() const;
  // Tolerant write: input larger than current dimension triggers grow_to;
  // input shorter than current dimension zero-fills the tail. Mirrors
  // PerceptualSpace.setPerceptualVector in the AI runtime so cross-runtime
  // /api/perceive payloads behave identically.
  void set_vector(const Vector& values);
  // Expand to newDimension, padding new slots with zeros. Never shrinks.
  void grow_to(int newDimension);
  void reset();
  Vector extract_machine_input(const PerceptualMapping& mapping) const;
  void merge_machine_output(const Vector& output, const PerceptualMapping& mapping);
  void update_region(int offset, const Vector& values);
  // Single-cell store. update_region is the region form and needs a Vector to
  // pass one double, which allocates once per cell — a real cost when 90% of
  // written cells hold exactly one contribution and need no fold at all
  // (ARBITER_CONTRACT.md 4.5). Same bounds contract as update_region.
  void set_cell(int cell, double value);

private:
  Vector values;
};

class PerceptionMapper {
public:
  explicit PerceptionMapper(int universalDimension = 256);
  Vector resolve_input_event_vector(const Vector& universalInputSpace, const PerceptualMapping& mapping);
  Vector resolve_input_event_vector_for_machine(const Vector& universalInputSpace, const Machine& machine);
  std::map<std::string, Vector> resolve_inputs_for_machines(const Vector& universalInputSpace, const std::map<std::string, Machine>& machines);
  void merge_output_into_perceptual_space(const Vector& outputVector, const PerceptualMapping& mapping);
  PerceptualSpace& perceptual_space();
  const PerceptualSpace& perceptual_space() const;
  void reset();
  Json diagnostic_mapping(const Vector& universalInputSpace, const std::map<std::string, Machine>& machines);

private:
  int dimension;
  PerceptualSpace space;
};

struct ActiveRegion {
  int offset = 0;
  int length = 0;
  std::string machineId;
  std::string type;
};

// Paging decision resolved by the governance contract — owner team, SLA,
// runbook URL, escalation policy — derived from the machine's metadata.
// Mirrors PagingDecision in src/services/GovernanceResolver.ts so the wire
// shape is byte-identical across runtimes.  `processStatus`, `ragStatusCode`,
// `escalationPolicy`, and `runbook` may be empty when the source machine
// hasn't declared the field; consumers should treat empty as "not set".
struct PagingDecision {
  std::string machineId;
  std::string machineName;
  std::string sequenceId;
  std::string ragStatusCode;      // "GREEN" | "AMBER" | "RED" | ""
  // The action the corpus prescribes for this determination, from the output
  // event's metadata. SEMANTIC_AUDIT_CONTRACT.md links a dispatch to its
  // re:Action through it, and the PE's escalation guardrail is keyed on it —
  // without it invariant 3 is unevaluable rather than passing
  // (RealityEngine_CI#365). Travels beside ragStatusCode because both come from
  // the same output.metadata map.
  std::string actionCode;         // e.g. "emergency-dispatch" | ""
  std::string processStatus;      // "ok" | "info" | "warning" | "error" | ""
  std::string ownerTeam;
  std::optional<int> slaSeconds;
  std::string runbook;
  std::string escalationPolicy;
  std::string contactPrimary;
  std::string contactSecondary;
  std::string description;
  std::string source;             // "rule-with-override" | "rule-only" | "machine-fallback"
  bool hasMachineGovernance = false;
};

struct DeprecationMark {
  std::string since;        // deprecatedAt
  std::string replacedBy;
  long ageDays = 0;
};

// One operation per machine per output region per step — the single
// contribution the machine presents into arbitration (FOLD_PLACEMENT.md 1).
//
// It used to be one operation per *asserted output*, so a machine whose seven
// CESs completed contributed seven values to the same cell and the cell arbiter
// resolved contention that belonged to the machine. FallDetection resolved to
// 2.0 on C++ and LSP and 0.0 on Scala that way — neither the maximum nor the
// minimum, because the answer depended on which subset fired and how each
// runtime broke ties among same-machine contributions (RealityEngine_CI#154).
// Folding first removes the contention rather than resolving it consistently.
struct MergeOperation {
  RegionMapping region;
  std::string machineId;
  // Corpus-declared and globally unique, and the reason it is here: the batch is
  // ordered by it. `machineId` is minted per runtime for any machine the corpus
  // does not declare an id for, so sorting on that gave three runtimes three
  // orders over identical content (RealityEngine_CI#374).
  std::string machineName;
  // The transformation the fold applied to produce `values`, so a PE folds
  // without a copy of the machine catalog (SURFACE_SPEC "What each entry
  // reports about its fold"; RealityEngine_CI#972).
  OutputMergeTransformation outputMergeTransformation = OutputMergeTransformation::Or;
  // The CESs whose completed Reality Events folded into `values` — sorted and
  // deduplicated. Replaces the scalar sequenceId: one operation now covers the
  // whole machine, so there is no single firing to name, and collapsing the set
  // to one arbitrarily chosen member is what the fold exists to stop.
  std::vector<std::string> sequenceIds;
  // The collection of potential outputs folded under the machine's
  // outputMergeTransformation. Never a zero vector standing in for "nothing":
  // a machine that completed no Reality Event, or whose fold refused, emits no
  // operation at all.
  Vector values;
  // Same field as MergeOperation.provenance in the AI runtime — emitted in
  // mergeBatch JSON so listeners can render the evidence chain alongside
  // the asserted output. Union over the contributors, order-preserved and
  // deduplicated.
  std::vector<std::string> provenance;
  // Resolved paging contract, joined over the contributors by severity rank
  // (FOLD_PLACEMENT.md 3). std::nullopt when no contributor's fired output is
  // covered by a triggerConfig rule — paging is opt-in per (sequenceId, values).
  std::optional<PagingDecision> governance;
  // A hold entry (SURFACE_SPEC "Latched and single-shot outputs", 1.6.3):
  // the latched cells a machine presented earlier and does not present now,
  // -1 elsewhere. Carries no sequence, provenance or K-line; never an assertion.
  bool hold = false;
  // Populated when ANY contributing sequence carries deprecatedAt — listeners
  // and dashboards use this to surface stale CESs without re-deriving from JSON.
  std::optional<DeprecationMark> deprecation;
};

// The Reality Events a machine completed in one step, and the evidence behind
// them. Separate from MergeOperation on purpose: an operation exists only when
// the machine has a value to present, and WHICH CESs completed is a fact about
// the step that survives the fold declining to produce one.
//
// This is what drives the event bus. Driving it off mergeBatch instead made a
// fold refusal retract the firings along with the value, so a meta machine
// subscribed to a producer whose fold refused would never see it fire — the
// producer completed its Reality Event and the subscriber was told nothing.
struct MachineFirings {
  std::string machineId;
  std::vector<std::string> sequenceIds;   // sorted, deduplicated
  std::vector<std::string> provenance;    // union, order-preserved, deduped
};

// Did this CES contribute to the folded value? The replacement for the
// `op.sequenceId == id` test that the scalar field used to allow. Membership,
// not equality: an operation covers every Reality Event the machine completed
// this step, so asking whether one of them fired is a set question now.
inline bool contributed(const MergeOperation& op, const std::string& sequenceId) {
  return std::find(op.sequenceIds.begin(), op.sequenceIds.end(), sequenceId)
         != op.sequenceIds.end();
}

// Secondary write triggered by a primary merge — emitted when a fired
// (machineId, sequenceId) matches a subscription declared by another
// machine via metadata.compose.subscriptions[*].  Latches 1.0 at the
// subscriber's bit offset so the next step's snapshot sees the producer's
// "fired" signal as an input bit.  Lets meta-CES domain workflows run as
// ordinary CESs over an event-bus region of perceptual space.  Mirrors
// EventBusWrite in src/engine/PerceptualSpaceRuntime.ts.
struct EventBusWrite {
  std::string producerMachineId;
  std::string producerSequenceId;
  std::string subscriberMachineId;
  int bitOffset = 0;
  double value = 1.0;
  std::vector<std::string> provenance;
};

struct MachineStepResult {
  std::string machineId;
  std::string machineName;
  Vector inputVector;
  // A single member of the machine's collection of potential outputs, chosen by
  // the arbiter. Which member that is has differed per runtime. Kept as-is so
  // existing consumers are unaffected; new ones should read mergedOutputVector.
  std::optional<Vector> outputVector;
  // The collection folded under the machine's outputMergeTransformation — what
  // the Reality Engine presents to the Perception Engine. nullopt when the
  // machine completed no Reality Event, which is not the same as a zero vector.
  std::optional<Vector> mergedOutputVector;
  // The transformation in force for this machine on this step, reported so the
  // knob can be observed rather than inferred.
  std::string outputMergeTransformation = "or";
  RegionMapping inputRegion;
  std::optional<RegionMapping> outputRegion;
  MachineTransitionResult transitionResult;
};

struct SimulationStep {
  int stepNumber = 0;
  long long timestamp = 0;
  Vector perceptualSpace;
  std::map<std::string, MachineStepResult> machineResults;
  std::vector<ActiveRegion> activeRegions;
  std::vector<MergeOperation> mergeBatch;
  // Empty when no subscriptions are active.  Same wire shape as the AI
  // runtime's step.eventBus so cross-runtime parity covers composition too.
  std::vector<EventBusWrite> eventBus;
  // Arbitration records for this step — contributors, rule applied, resolved
  // value, and what was suppressed. A discarded contribution has to stay
  // attributable (ARBITER_CONTRACT.md 6).
  std::vector<ArbitrationRecord> arbitration;
};

// Trajectory observation — the two histories the cross-engine trajectory proof
// reads (RealityEngine_CI#148).  Definitions, wire shape and ordering are
// specified in SURFACE_SPEC.md, "Trajectory histories".
//
//   OSRE(n)  the output reality event vector — the resolved output-cell writes
//            committed by the corpus at step n.  Observed at the commit, which
//            is the only moment the corpus's output for the step exists as a
//            single-valued vector.
//   ISRE(n)  the input space reality event vector — the perceptual space as
//            presented to the corpus at step n.  Observed immediately before
//            the machines' input snapshots are taken from it, so the recorded
//            vector and the vector the corpus read cannot differ.
//
// Carried sparsely: a cell absent from `nonZero` is zero.  The dense vector is
// 16k+ cells and a handful are ever non-zero, so sparse is the difference
// between a history that can be kept and one that cannot.  It is lossless —
// `length` and the (index, value) pairs reconstruct the dense vector exactly,
// which is what makes a first-divergent-index comparison possible.
struct TrajectoryCell {
  int index = 0;
  double value = 0.0;
};

struct TrajectoryEntry {
  int stepNumber = 0;
  int length = 0;                       // cells in the full input space
  std::vector<TrajectoryCell> nonZero;  // ascending index
};

struct WorkerPoolMetrics {
  size_t workers = 0;
  size_t queued = 0;
  size_t active = 0;
  size_t completed = 0;
  size_t rejected = 0;
  size_t capacity = 0;
};

// Semantic audit trail — re:SequenceObservation records emitted while
// machines process input.  Shapes and IRI rules are specified in
// RealityEngine_Machines docs/SEMANTIC_AUDIT_CONTRACT.md (milestone M5); the
// server joins the corpus semantics manifest at read time to attach IRIs.
struct SequenceObservation {
  long long at = 0;
  std::string machineId;
  std::string machineName;
  std::string sequenceId;
  std::string stepId;
  bool completed = false;
  std::string determinationId;  // empty when the step emitted no output
  std::string actionCode;
  std::string ragStatus;
};

class SemanticAuditLog {
public:
  static constexpr size_t Capacity = 1000;
  // Append every matched step of every sequence in `result`.
  void record(const Machine& machine, const MachineTransitionResult& result);
  // Oldest-to-newest, at most `limit` most recent observations.
  std::vector<SequenceObservation> recent(size_t limit) const;
  size_t size() const;
  void clear();

private:
  mutable std::mutex mutex;
  std::deque<SequenceObservation> records;
};

// CES coverage telemetry — matched/activated/output counters keyed by
// (machineId, sequenceId, vectorId).  Mirrors src/services/CesCoverageRegistry.ts
// in the AI runtime so the /metrics endpoints in both engines share the same
// metric names, label sets, and unfired-* gauge derivations.
class CesCoverageRegistry {
public:
  void record(const Machine& machine, const MachineTransitionResult& result);
  // Bump the paging-decisions counter.  Called by the spaceRuntime whenever
  // a mergeBatch entry carries a resolved governance contract.
  void record_paging_decision(const std::string& ownerTeam,
                              const std::string& processStatus,
                              const std::string& ragStatusCode,
                              const std::string& machineId);
  // Bump the deprecated-fires counter — emitted as ces_deprecated_fires_total.
  void record_deprecated_fire(const std::string& machineId,
                              const std::string& machineName,
                              const std::string& sequenceId,
                              const std::string& replacedBy);
  void reset();
  // Render Prometheus text-format exposition.  Caller passes every registered
  // machine so we can derive the unfired-* gauges from the corpus, not just
  // the counters we've seen.  `baseLabels` is stamped onto every metric line
  // (used to attach a runtime="cpp" identifier so a single Prometheus scrape
  // config can drive a cross-runtime Grafana dashboard).
  std::string to_prometheus_text(const std::map<std::string, Machine>& machines,
                                 const std::vector<std::pair<std::string, std::string>>& baseLabels = {}) const;

private:
  // Tab-separated keys to keep a single std::map alloc instead of nested maps.
  std::map<std::string, long long> matched;          // mid \t mname \t sid \t vid
  std::map<std::string, long long> activated;        // mid \t mname \t sid \t vid
  std::map<std::string, long long> outputs;          // mid \t mname \t sid
  std::map<std::string, long long> steps;            // mid \t mname
  std::map<std::string, long long> pagingDecisions;  // team \t pstatus \t rag \t mid
  std::map<std::string, long long> deprecatedFires;  // mid \t mname \t sid \t replacedBy
  long long startedAtMs = now_ms();
};

class PerceptualSpaceRuntime {
public:
  // Wall clock per phase of a step, for the serialised region that runs after
  // the machine futures join. The OSRE build is ~86% of a step
  // (RealityEngine_CI#256) and "the serialised build" is not a thing anyone can
  // act on — this says which part of it.
  //
  // Deliberately NOT on SimulationStep. That is the parity wire and byte
  // equivalence across the runtimes is the acceptance test; a timing field
  // would differ on every run of every engine by construction. Exposed through
  // /api/metrics instead, which is not compared.
  //
  // Plain integers, not atomics: every mutation happens inside run_phases and
  // every read happens in the /api/metrics handler, and both hold
  // spaceRuntimeMutex. Atomics here would also make the runtime non-copyable.
  struct PhaseTimings {
    std::uint64_t steps           = 0;  // denominator for all of the below
    std::uint64_t machineJoinNs   = 0;  // the barrier itself — waiting on the last machine
    std::uint64_t coverageNs      = 0;  // CES coverage + semantic audit record
    std::uint64_t mergeBuildNs    = 0;  // fold per machine, governance join, merge batch
    std::uint64_t mergeSortNs     = 0;  // canonical ordering of the batch
    std::uint64_t fanInNs         = 0;  // counting contributions per cell
    std::uint64_t gatherNs        = 0;  // building Contributions for contended cells
    std::uint64_t resolveNs       = 0;  // resolve_all
    std::uint64_t commitNs        = 0;  // writing resolved cells + OSRE nonZero
    std::uint64_t eventBusNs      = 0;  // apply_event_bus
    std::uint64_t spaceCopyNs     = 0;  // step.perceptualSpace = space.vector()
    std::uint64_t activeRegionsNs = 0;  // active region build + canonical sort

    // Inside merge_build, which is ~70% of the step. Off by default — these sit
    // in a loop over every machine, so unlike the phase probes above they would
    // cost a measurable fraction of the thing they measure if always on.
    // Enable with RE_PHASE_DETAIL=1 or PATCH /api/runtime/options
    // {"phaseDetail":true}. Zero when disabled, and the metric omits them.
    std::uint64_t foldNs          = 0;  // fold_outputs — the intra-machine fold
    std::uint64_t machineResultNs = 0;  // building + inserting MachineStepResult
    std::uint64_t governanceNs    = 0;  // resolve_governance + severity ranking
    std::uint64_t coveragePagingNs = 0; // paging-decision / deprecated-fire records
    std::uint64_t mergeOpNs       = 0;  // MergeOperation construction

    // The five universal step phases (SURFACE_SPEC.md, "phaseDetail"), each the
    // span between two declared boundaries: B0 step start, B1 ISRE captured,
    // B2 every composer joined, B3 OSRE resolved, B4 pair committed, B5
    // completion published. Gated by phaseDetail like the sub-phases above;
    // stepDetailSteps counts the steps they were measured over.
    std::uint64_t stepPhaseNs[5]  = {0, 0, 0, 0, 0};
    std::uint64_t stepDetailSteps = 0;
  };
  // Map across machines, in parallel, over one atomic collection
  // (SURFACE_SPEC.md, "POST /api/engine/process"; RealityEngine_CI#254).
  //
  // Lives here rather than in the route because the machines that RUN are the
  // runtime's, and because the domain worker pool the fan-out uses is in this
  // translation unit. The route previously walked the SERVER's machine registry, whose
  // copies carry transitionsInhibited — so every machine refused to transition
  // and the route could never produce an output. Scala and LSP both return 167
  // outputs on the same input where this returned 0.
  // `input` is either a Universal Reality Event — length equal to this
  // runtime's dimension, decomposed per machine at its declared
  // perceptualMapping.input — or a machine-space vector applied to every
  // machine unchanged (SURFACE_SPEC.md, "The input may be universal or
  // machine-space, and length says which"; RealityEngine_CI#267).
  std::vector<EngineProcessOutput> process_across_machines(const Vector& input);

  // Drive ONE running machine, by id.
  //
  // The per-machine process routes need this for the same reason
  // process_across_machines does, and #254 fixed only the engine-wide one: the
  // server's machine registry copies all carry transitionsInhibited, so
  // `machines.find(id)->second.process_input(...)` returns the shape of a
  // machine that matched nothing — 200, `sequenceResults: {}`,
  // `totalInputs: 0`, on every machine, forever. LSP and Scala return three
  // sequence results on the same call.
  //
  // Returns nullopt when no machine carries `id`, so the route answers 404
  // rather than manufacturing an empty transition for a machine that is absent.
  std::optional<MachineTransitionResult> process_machine(
      const std::string& machineId, const Vector& input,
      std::optional<ComparatorType> overrideType = std::nullopt);

  // The same evaluation against a copy, persisting nothing — what-if asks what
  // WOULD happen. The copy clears inhibition: a copy of an inhibited machine is
  // still inhibited, which is what made the whatif routes inert in the same way
  // and for the same reason.
  //
  // Copied from the RUNNING machine, so the question is asked of the state the
  // universe is actually in. Copying the machine registry's copy asks it of the
  // machine as declared at load, which is a different and much less useful
  // question — and silently so.
  std::optional<MachineTransitionResult> whatif_machine(
      const std::string& machineId, const Vector& input,
      std::optional<ComparatorType> overrideType = std::nullopt) const;

  // Runtime controls — SURFACE_SPEC.md, "/api/engine/config".
  //
  // transitionsInhibited is machine-scoped: one value per machine, not one for
  // the engine. It is exposed here rather than read off the machine registry because
  // the machines that RUN are the runtime's, and the control has to describe
  // the collection whose behaviour it governs.
  std::map<std::string, bool> transitions_inhibited() const;
  // Returns false when no machine carries `id`, so the route can answer 404
  // rather than silently accepting a write that lands nowhere.
  bool set_transitions_inhibited(const std::string& id, bool value);
  void set_transitions_inhibited_all(bool value);

  const PhaseTimings& phase_timings() const { return phaseTimings; }
  void reset_phase_timings() { phaseTimings = PhaseTimings{}; }
  bool phase_detail() const { return phaseDetail; }
  void set_phase_detail(bool on) { phaseDetail = on; }

  explicit PerceptualSpaceRuntime(int dimension = 0);
  int dimension() const;
  // Required dimension across all currently registered machines —
  // max(offset + length) over every input and output mapping. Returned by
  // /api/runtime/vector-space so external clients can detect a stale PE.
  int required_dimension() const;

  // Widen the perceptual space. Returns false without mutating for ANY request
  // that would not widen it — the space is read-only downward (SURFACE_SPEC,
  // "PUT /api/config/dimension is read-only downward"; RealityEngine_CI#425).
  //
  // The floor is max(required_dimension(), dimension()): a request below what
  // the resident corpus needs, and equally a request below the width the engine
  // already has, are both refused. The caller answers 400 and names the bound.
  //
  // Refused rather than clamped, and refused rather than accepted-and-ignored.
  // Answering 200 for a request that did not take effect is the failure this
  // route already had in three different forms, and it is the same shape as
  // reporting a launch seed where a runtime fact was asked for (#364): the
  // caller cannot tell a write that worked from one that did nothing.
  bool widen_to(int requested);
  // Bumped on every add_machine / remove_machine that changes the
  // dimension or the set of mappings. External clients can cache shape
  // assumptions keyed by this value.
  long mapping_version() const;
  // Coverage telemetry accumulated across every process_immediate / step call.
  CesCoverageRegistry& ces_coverage();
  const CesCoverageRegistry& ces_coverage() const;
  // Semantic audit trail accumulated across the same calls (milestone M5).
  SemanticAuditLog& semantic_audit();
  const SemanticAuditLog& semantic_audit() const;
  // Number of declared (subscriberMachine, producerMachineId, producerSequenceId)
  // subscriptions, summed across all registered meta-machines.
  size_t event_bus_subscription_count() const;
  void add_machine(const Machine& machine);
  bool remove_machine(const std::string& machineId);
  // A re-deployment (#972): MACHINE replaces the running machine with its id in
  // one assignment, keeping the activity it carries (already synchronized by
  // the caller). False when no machine has that id.
  bool replace_machine(const Machine& machine);
  // The machine as it is *running*, Reality Event activation included.
  //
  // add_machine keeps two copies: one in the server's machine registry and one
  // here, and only this one is stepped. Serving machine detail from the machine
  // registry therefore reported every RE with its initial isActive no matter how
  // far the machine had advanced, so activation was unobservable from outside the
  // process (#37). nullptr when this spaceRuntime holds no such machine — a
  // machine without a perceptualMapping is never added here.
  const Machine* running_machine(const std::string& machineId) const;
  // The operational machine corpus — every machine this spaceRuntime is stepping.
  //
  // The server keeps a second machine registry, of machines as declared, which
  // is never stepped. Anything answering "what is the engine running" must come
  // from here; the machine registry answers "what was loaded", which is a
  // different question and has repeatedly been served in place of this one
  // (#37, #58).
  const std::map<std::string, Machine>& running_machines() const;
  // Retune the merge knob on the machine this spaceRuntime is stepping. The
  // machine registry holds a separate copy; both are set so a read of either agrees.
  bool set_output_merge_transformation(const std::string& machineId, OutputMergeTransformation t);
  bool set_output_merge_locked(const std::string& machineId, bool locked);
  void configure(std::vector<Vector> inputSequence, RegionMapping inputRegion, long stepDelayMs, std::optional<int> maxSteps = std::nullopt);
  void start();
  void stop();
  void reset();
  // Domain fail-safe vector (s_safe, GOV-R25; SURFACE_SPEC.md
  // GET|PUT /api/engine/failsafe, POST /api/engine/failsafe/activate|release).
  Json failsafe_json() const;
  std::pair<int, Json> set_failsafe(const Json& body);
  std::pair<int, Json> activate_failsafe(const std::string& reason);
  Json release_failsafe();
  std::optional<SimulationStep> step();
  SimulationStep process_immediate(const Vector& vector, std::optional<ComparatorType> overrideType = std::nullopt);
  Json machine_graph_data() const;
  Json state_json() const;
  std::vector<SimulationStep> history() const;
  void set_history_limit(size_t limit);
  size_t history_limit() const;
  // Ascending stepNumber — oldest first.  The step history above is newest
  // first because it is read as "what just happened"; these are read as
  // sequences to be compared element by element, and the index of the first
  // disagreement is the answer they exist to give.
  std::vector<TrajectoryEntry> osre_history() const;
  std::vector<TrajectoryEntry> isre_history() const;
  // Snapshot restore (RealityEngine_CI#287; SURFACE_SPEC "Routes", restore).
  // Each named machine's events take exactly the listed active state; an event
  // not listed is inactive and not just-matched. Restored events start a fresh
  // predecessor chain: a snapshot carries no provenance, which OSRE values do
  // not depend on. Returns the names it found.
  struct RestoreEntry { std::string sequence, event; bool justMatched = false; };
  std::set<std::string> restore_active_lists(const std::set<std::string>& machineNames,
                                             const std::map<std::string, std::vector<RestoreEntry>>& byMachine);
  // A corpus-scope restore: the trajectory history becomes the snapshot's
  // pairs and the next /api/perceive commits step `lastStep + 1`.
  void restore_history(std::vector<TrajectoryEntry> isre, std::vector<TrajectoryEntry> osre, int lastStep);
  // The arbitration records of the most recent committed step -- what
  // GET /api/arbitration serves with retention off. Empty before the first
  // step and after a reset (RealityEngine_CI#296).
  const std::vector<ArbitrationRecord>& last_arbitration() const;
  // The step completion point (RealityEngine_CI#375). Called with a step's
  // number at the instant its (ISRE, OSRE) pair is committed -- after every
  // composer has joined and OSRE has resolved -- and with -1 when reset
  // clears the histories. Runs on the stepping thread, under whatever lock the
  // caller holds for the step, so the observer it notifies sees the pair and
  // the completion together.
  std::function<void(long)> onStepCommitted;
  // The step being committed, while onStepCommitted runs for it; nullptr
  // otherwise (and for a reset). The K-line tracker reads it (#603).
  const SimulationStep* committing_step() const { return committingStep; }
  // The newest ISRE and OSRE entries, without copying the histories; nullptr
  // when none is held.
  const TrajectoryEntry* last_isre() const { return isreHistory.empty() ? nullptr : &isreHistory.back(); }
  const TrajectoryEntry* last_osre() const { return osreHistory.empty() ? nullptr : &osreHistory.back(); }
  void set_trajectory_limit(size_t limit);
  size_t trajectory_limit() const;
  PerceptualSpace& perceptual_space();
  int current_step() const;
  bool is_running() const;
  bool is_configured() const;
  long step_delay_ms() const;

private:
  SimulationStep run_phases(int stepNumber, std::optional<ComparatorType> overrideType);
  PhaseTimings phaseTimings;
  bool phaseDetail = false;
  // Universal step-phase clock: whether the step in progress is measured
  // (captured at B0, so a toggle mid-step cannot split one step's phases), and
  // the last boundary crossed.
  bool stepPhaseActive = false;
  std::chrono::steady_clock::time_point stepPhaseMark{};
  void tick_step_phase(int phase);
  int initialDimension;
  PerceptualSpace space;
  std::map<std::string, Machine> machines;
  std::vector<SimulationStep> steps;
  std::vector<TrajectoryEntry> osreHistory;
  std::vector<TrajectoryEntry> isreHistory;
  // Held apart from `steps` so it neither depends on historyLimit nor is found
  // by position in a newest-first list: the route read `steps.back()`, which
  // is the OLDEST retained step, so after any second step it served the wrong
  // one (RealityEngine_CI#296 baseline finding A, and the C++ half of #283).
  std::vector<ArbitrationRecord> lastArbitration;
  const SimulationStep* committingStep = nullptr;
  size_t maxTrajectory = 1024;
  // Appends ISRE(n) and OSRE(n) together.  They are captured at their own
  // observation points inside the step and recorded in one action, so no
  // observer can see a step whose trajectories are half-written.
  void record_trajectory(TrajectoryEntry isre, TrajectoryEntry osre);
  std::vector<Vector> configuredInputSequence;
  RegionMapping configuredInputRegion;
  long configuredStepDelayMs = 100;
  std::optional<int> configuredMaxSteps;
  // 250, declared in SURFACE_SPEC.md ("Phase 2 — the observational filters")
  // rather than chosen here. It was 256 on this runtime, 250 on LSP and 1000 on
  // Scala: three reasonable values for one control, which is what happens when
  // each runtime picks its own.
  size_t maxHistory = 250;
  int currentStep = 0;
  int immediateStepCount = 0;
  bool running = false;
  bool configured = false;
  long mappingVersion = 0;
  CesCoverageRegistry coverage;
  SemanticAuditLog semanticAudit;
  struct ComposeSubscription {
    std::string subscriberMachineId;
    int bitOffset = 0;
    std::string producerMachineId;
    std::string producerSequenceId;
  };
  // Keyed by `producerMachineId|producerSequenceId`.  Maps producer-fired
  // events to the list of subscribers that want a bit latched.
  std::map<std::string, std::vector<ComposeSubscription>> eventBusSubscriptions;
  // Bits that have fired at least once since reset.  Re-applied at the
  // top of every process_immediate call so a caller-provided input vector
  // (which zero-fills past its length) doesn't clobber persistent
  // workflow milestones.  Same semantic as latchedEventBits in the AI
  // PerceptualSpaceRuntime.
  std::set<int> latchedEventBits;
  // Output cells each machine has presented since the last reset, by
  // (machineId, region offset) (SURFACE_SPEC "Latched and single-shot
  // outputs", 1.6.3). A latched cell keeps its value; any other holds -1.
  struct HeldRegion {
    std::string machineName;
    OutputMergeTransformation transformation = OutputMergeTransformation::Or;
    RegionMapping region;
    Vector values;
    std::vector<char> latched;
  };
  std::map<std::pair<std::string, int>, HeldRegion> heldOutputs;
public:
  // A snapshot keeps the held output cells and a restore re-instantiates them
  // (SURFACE_SPEC "The snapshot body", `heldAfter`; RealityEngine_CI#1108).
  // One entry per region a machine has presented into since the last reset,
  // with its latched cells as absolute [cell, value] pairs; every other cell
  // of the region holds -1.
  struct HeldSnapshot {
    std::string machine;
    RegionMapping region;
    std::vector<std::pair<int, double>> latched;
  };
  std::vector<HeldSnapshot> held_snapshot() const;
  // Installs `held` for the machines in `machineNames` (their held cells are
  // already cleared by restore_active_lists); entries naming a machine that
  // is not resident are skipped.
  void restore_held(const std::set<std::string>& machineNames, const std::vector<HeldSnapshot>& held);
private:
  // Updates heldOutputs from this step's presenting entries and appends the
  // hold entries; returns the cells to commit -1 directly.
  std::vector<int> apply_output_latches(SimulationStep& step,
                                        const std::map<std::pair<std::string, int>, std::vector<char>>& latchedWrites);
  struct FailSafeState {
    std::map<int, double> vector;
    std::vector<int> triggerCells;
    bool active = false;
    std::string reason;
    std::optional<int> activatedAtStep;
    bool configured() const { return !vector.empty(); }
    int max_cell() const { return vector.empty() ? 0 : (vector.rbegin()->first + 1); }
    void reset_active() {
      active = false;
      reason.clear();
      activatedAtStep.reset();
    }
  } failSafe;
  void apply_failsafe_on_commit(int stepNumber, TrajectoryEntry& osre);
  // Pre-computed edge list — rebuilt whenever machines are added or removed so
  // machine_graph_data() does not recompute an O(n²) overlap check on every request.
  mutable Json::Array cachedEdges;
  mutable bool edgesDirty = true;
  void rebuild_edge_cache() const;
  std::vector<EventBusWrite> apply_event_bus(const std::vector<MachineFirings>& firings);
};

struct SourceConfig {
  std::string kind = "simulated";
  std::string id;
  std::string name;
  RegionMapping region;
  bool active = true;
  std::string machineId;
  std::string machineName;
  std::string sequenceName;
  std::vector<Vector> inputs;
  Json sequenceMetadata = Json::Object{};
  Json testSequence = Json::Object{};
  bool loop = true;
  SimPattern pattern = SimPattern::Constant;
  double frequency = 1.0;
  double amplitude = 1.0;
  double dcOffset = 0.0;
  std::string sensorId;
  Vector lastValue;
  std::optional<long long> lastUpdated;
  long ttlMs = 5000;
  // Provenance — which integration feeds this source ("mqtt", "openclaw",
  // "ollama", "healthkit", "carekit", "localai", "signal", "a2a",
  // "a2a.foreign.<uuid>").  Empty for manually created sources; omitted from
  // JSON when unset.
  std::string origin;
  // Cross-instance AAuth attribution (AAUTH-16): verified foreign instance URN
  // (`urn:uuid:<origin_uuid>`) and isolation marker. Omitted from JSON when
  // unset / local.
  std::string originInstance;
  bool foreignOrigin = false;
  // Activation instant: the globalStep at which this source last became
  // active (ARBITER_CONTRACT.md §4.4b). Within a composition tier the source
  // activated earliest keeps a contended cell. Not serialised on the source
  // listing; reported by GET /api/sources/contention.
  long long activatedAt = 0;
  // The RE-Clock {instance, lamport} of the request that last wrote this
  // source's value, or null (an MQTT delivery, a writer without a clock): the
  // composition record's causedBy (RealityEngine_CI#603).
  Json causedBy = nullptr;
};

// The RE-Clock {instance, lamport} the request being handled on this thread
// presented, or null (participant_clock.hpp sets it before each route).
extern thread_local Json currentRequestClock;

// One contended cell from the most recent push assembly (§4.4b).
struct SourceRef {
  std::string id;
  std::string name;
  std::string kind;
  long long activatedAt = 0;
};
struct ContendedCell {
  int cell = 0;
  std::string resolution;  // "incumbent" | "live-over-seed"
  SourceRef winner;
  std::vector<SourceRef> suppressed;  // canonical (name, id) order
};
// The OSRE side of a fold cell: the writing machine's name (first by name where
// several cover the cell) and its declared outputMergeTransformation (§4.4b).
struct OsreFoldCell {
  std::string machine;
  std::string transformation = "or";
};
// One Source-vs-OSRE fold of a push assembly (ARBITER_CONTRACT.md §4.4b,
// amended 2026-10-04, RealityEngine_CI#525).
struct FoldRecord {
  int cell = 0;
  std::string resolution;    // "declared-rule" | "osre-fold"
  std::string rule;          // declared-rule: the rule applied
  std::string op;            // osre-fold: T_M
  std::string declaredRule;  // osre-fold on a declared cell the fold could not apply
  std::string review;        // "provider-unranked": the cell does not name the source's provider
  std::string machine;
  double osreValue = 0.0;
  SourceRef source;
  std::string provider;
  double sourceValue = 0.0;
  double resolved = 0.0;
  std::string kept;          // "osre" | "source" | "both" | "combined"
};
// The contract provider of a source (§4.4b): the first `.` segment of its
// origin through the surface aliases (openclaw -> acp, ollama/localaistack ->
// localai); an empty origin or `signal` falls back to kind.
std::string source_provider(const SourceConfig& source);
struct ContentionCounter {
  long long contended = 0;   // transitions in which the source shared a cell
  long long suppressed = 0;  // transitions in which it lost at least one cell
};

class PerceptionEngine {
public:
  explicit PerceptionEngine(int vectorDimension = 256);
  MatchAlgorithm matchAlgorithm = MatchAlgorithm::Gte;
  long long globalStep = 0;

  SourceConfig add_source(SourceConfig source);
  std::optional<SourceConfig> register_a2a_ingress_source(const Json& values,
                                                          const Json& ext,
                                                          const std::string& originInstance = "",
                                                          bool foreignOrigin = false);
  // Clear a source's stored active flag. Activation is earned through ingress;
  // deactivation is an operator action and is honoured directly (#43).
  bool deactivate_source(const std::string& id);
  bool reconcile_expired_source(const std::string& id, const Json& expected);
  bool remove_source(const std::string& id);
  std::optional<SourceConfig> get_source(const std::string& id) const;
  std::vector<SourceConfig> get_sources() const;
  // Active sources in composition order: seed (test) tier, then live; within a
  // tier newest activation first, then descending (name, id), so the incumbent
  // writes last — see assemble_vector and ARBITER_CONTRACT.md §4.4b.
  std::vector<const SourceConfig*> active_sources_canonical() const;
  // Cells written by more than one active source, resolved as assemble_vector
  // resolves them. Pure: computing it neither records nor counts.
  std::vector<ContendedCell> source_contention() const;
  // Record the contention of the assembly a push is about to send, and add it
  // to the per-source counters. Called from the push path only.
  void record_contention();
  // GET /api/sources/contention payload.
  Json contention_json() const;
  // The OSRE cells of the last push — cell -> the declared
  // outputMergeTransformation of the machine whose output wrote it
  // (ARBITER_CONTRACT.md §4.4b). A source on one of these cells is folded with
  // the OSRE value by that operator over [0..1] instead of replacing it.
  void set_osre_fold(std::map<int, OsreFoldCell> cells);
  // A bare operator per cell, no machine name (tests). Named apart from
  // set_osre_fold: as an overload, {{50, "or"}} could also aggregate-initialise
  // an OsreFoldCell (machine = "or"), and GCC rejects the call as ambiguous.
  void set_osre_fold_ops(const std::map<int, std::string>& cells);
  bool update_sensor_value(const std::string& sensorId, const Vector& values);
  // `folds`, when given, receives every Source-vs-OSRE fold of this assembly,
  // ascending by cell. Only the push records them (record_contention).
  Vector assemble_vector(std::vector<FoldRecord>* folds = nullptr) const;
  // Who won each input cell of the assembly record_contention() last resolved:
  // a source (its id, kind, origin and causedBy) or the feedback term. Source
  // cells the fold kept for OSRE, and OSRE cells no source wrote, are feedback
  // (RealityEngine_CI#603, owner 2026-11-27).
  struct CompositionCell {
    int cell = 0;
    bool feedback = false;
    std::string id, kind, origin;
    Json causedBy = nullptr;
  };
  std::vector<CompositionCell> composition() const;
  void update_from_perceptual_space(const Vector& values);
  void clear_clone_block(int offset);
  void advance();
  void reset();
  // `lastPush` is the last step object, not a timestamp: SURFACE_SPEC.md,
  // "`lastPush` is the last step, not when it happened". `Json(nullptr)` before
  // any push. The timestamp a caller used to read is `lastPush.timestamp`,
  // carried inside the object, so nothing is lost (RealityEngine_CI#407).
  Json state_json(const Json& lastPush, bool autoRunning, long autoIntervalMs) const;
  // Number of elements this engine will actually read and write.  Grows as
  // sources are added and as the RE reports a larger perceptual space, so a
  // machine whose perceptualMapping extends past the configured default still
  // receives input.  Reported as perceptionDimension.
  int vector_dimension() const { return dimension; }

private:
  Vector source_values(const SourceConfig& source) const;
  // Expand persistentVector and dimension to cover [0, requiredEnd).
  // `context` names the machine/source that required the growth so the log
  // line is diagnosable.
  void ensure_capacity(int requiredEnd, const std::string& context);
  std::map<std::string, SourceConfig> sources;
  std::vector<ContendedCell> lastContention;
  std::map<int, OsreFoldCell> osreFold;
  std::vector<FoldRecord> lastFolds;
  long long lastContentionTransition = 0;
  std::map<std::string, ContentionCounter> contentionCounters;
  std::map<std::string, int> testStep;
  std::map<std::string, Vector> walkState;
  int dimension = 256;
  Vector persistentVector;
  std::set<int> retiredSourceCells;
};

// Loader options — `strictSta=true` runs the Single Transition Assumption
// analyzer (see reality/sta_checker.hpp) on the raw JSON before construction
// and throws sta::StaViolationError when a machine tagged
// `metadata.severity == "life-safety"` carries any intra-sequence HD>1
// transition.  Non-life-safety machines are accepted regardless.  Default
// strictSta=false preserves the historical permissive behaviour.
struct LoadOptions {
  bool strictSta = false;
};

// A machine is interned only if its CESs are disjoint (SURFACE_SPEC "CESs are
// disjoint"): within one sequence an event id appears once, and every
// nextEventIds entry names an event of its own sequence. The loader throws
// this for a machine that fails, before anything is constructed; boot logs
// and skips it, and the POST routes answer 422.
//
// It is also the base of every interning refusal that answers the same way
// (`error` names which): DontCareMisuse below.
struct NotDisjoint : std::runtime_error {
  std::string machine;
  std::vector<std::string> events;
  std::string error;
  NotDisjoint(std::string m, std::vector<std::string> e, std::string err = "CESs are not disjoint")
      : std::runtime_error(err), machine(std::move(m)), events(std::move(e)), error(std::move(err)) {}
};
// SURFACE_SPEC "A machine's alphabets": an element {"value": -1} that also
// declares threshold or comparatorType, or -1 in an outputEvents vector.
// Refused exactly like a machine that is not disjoint.
struct DontCareMisuse : NotDisjoint {
  DontCareMisuse(std::string m, std::vector<std::string> e)
      : NotDisjoint(std::move(m), std::move(e), "don't-care symbol misused") {}
};
// The ids of the events that misuse the don't-care symbol, sorted and unique.
std::vector<std::string> dont_care_violations(const Json& machine);
// The event ids that break disjointness, sorted and unique; empty when the
// machine's CESs are disjoint.
std::vector<std::string> ces_disjoint_violations(const Json& machine);

Machine load_machine_from_json_string(const std::string& raw,
                                      std::optional<std::string> id = std::nullopt,
                                      const LoadOptions& opts = {});
std::vector<Machine> load_machines_from_directory(const std::string& directory,
                                                  const LoadOptions& opts = {});
// Resolve a corpus filename under DIRECTORY: flat path first, then a
// recursive basename search (corpus files may live in machines/domains/<x>/;
// filenames are globally unique). Returns DIRECTORY/FILENAME when not found
// so callers keep their existing not-found handling.
std::filesystem::path find_machine_file(const std::filesystem::path& directory,
                                        const std::string& filename);

Json to_json(const RegionMapping& r);
Json to_json(const PerceptualMapping& m);
Json to_json(const OutputVector& o);
Json to_json(const SequenceResult& r);
Json to_json(const MachineTransitionResult& r);
// Subset selector for a step response (RealityEngine_CI#367).
//
// `POST /api/perceive` answered with the whole universe on every call. A caller
// driving one machine received every other machine's entries too — measured on
// DLX001 with the full corpus, step 0 came back with 438 mergeBatch entries,
// none of them in that machine's declared output region. Thousands of those
// exhausted the LSP and Scala heaps mid-sweep and killed both runtimes.
//
// Selection is by **sequence id** rather than by region: a region can have more
// than one writer, a sequence id cannot, so the sequence is the only attribution
// that is unambiguous. Machine *names* rather than ids, because ids are minted
// per runtime and are not comparable across the quorum.
//
// `active == false` means no selector was supplied and the full step is emitted,
// byte-for-byte as before. An *empty* selection is not the same thing: it means
// the caller asked for something this step did not produce, and the honest
// answer is nothing rather than everything.
struct StepSelector {
  bool active = false;
  std::set<std::string> sequenceIds;
  std::set<std::string> machineNames;

  bool wantsSequence(const std::string& id) const { return sequenceIds.count(id) > 0; }
  bool wantsMachineName(const std::string& n) const { return machineNames.count(n) > 0; }
};

Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace,
             bool includeActiveRegions, const StepSelector& selector);
Json to_json(const SimulationStep& step);
Json to_json(const SimulationStep& step, bool includeMachineResults);
Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace);
// includeActiveRegions=false omits `activeRegions` entirely rather than
// emitting an empty array (SURFACE_SPEC.md). It is an observation surface —
// nothing reads it to produce the next result — and it scales with the
// corpus rather than with what fired (RealityEngine_CI#259).
Json to_json(const SimulationStep& step, bool includeMachineResults, bool includePerceptualSpace,
             bool includeActiveRegions);
Json to_json(const TrajectoryEntry& entry);
Json to_json(const SourceConfig& source);
// The reported `active` is stored AND validated at every read
// (RealityEngine_CI#175), so serializing a source needs a clock. Pass `now`
// when serializing more than one source, so a whole payload is validated
// against a single reading; the one-argument form takes its own.
Json to_json(const SourceConfig& source, long long now);
Json worker_pool_metrics_json();
Json to_json(const PagingDecision& d);

bool is_allowed_bits_per_element(int bits);
void validate_cell_range(const Vector& values, int bitsPerElement);
std::vector<unsigned char> pack_cells(const Vector& values, int bitsPerElement);
Vector unpack_cells(const std::vector<unsigned char>& bytes, size_t length, int bitsPerElement);
std::string encode_packed_base64(const Vector& values, int bitsPerElement);
StorageFootprint storage_footprint(size_t length, int bitsPerElement);

// Resolve a paging contract for one fired output.  Walks
// machine.metadata.triggerConfig.rules looking for a (sequenceId, values)
// match, then merges in metadata.governance defaults.  Returns std::nullopt
// when no rule matches.  Same precedence as the AI runtime:
//   rule.governance.<field>  →  machine.metadata.governance.<field>  →  null.
std::optional<PagingDecision> resolve_governance(
    const Machine& machine, const std::string& sequenceId, const std::vector<double>& values);

} // namespace reality
