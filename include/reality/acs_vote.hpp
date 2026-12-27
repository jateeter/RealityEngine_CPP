#pragma once

// The ACS Guardian vote on POST /api/engine/process (SURFACE_SPEC 1.7.0,
// RealityEngine_CI#1175): a body with `acsVote` is decided by the instance's
// per-call policy (a K7 decision table, A2A_FRAMEWORK_SPEC § 7.1) and answered
// with a CI#929 verdict signed by the instance's own key. A vote commits
// nothing: no step, no clock tick, no history record, no machine touched.
// RealityEngine_CI's config/acs-vote-golden.json holds the vectors every voter
// is held to.

#include "reality/json.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace reality::acs {

using Json = reality::json::Value;

// A refused vote: 400 for a malformed body, 503 for an instance that cannot vote.
struct VoteError {
  int status;
  std::string message;
};

// Every reason the document is refused at boot; empty when it loads.
std::vector<std::string> policy_errors(const Json& policy);

class Voter {
public:
  // Throws std::runtime_error with the reason the instance cannot vote.
  Voter(Json policy, const std::string& keyHex, std::string instanceUuid);

  // One acsVote body's signed acsVerdict, or the refusal.
  Json vote(const Json& acsVote, std::optional<VoteError>& error) const;

  const std::string& policy_digest() const { return digest_; }

private:
  Json policy_;
  std::string digest_;
  std::vector<uint8_t> key_;
  std::string instanceUuid_;
};

// The voter from RE_ACS_POLICY_PATH and INSTANCE_ACS_KEY_FILE, read once at
// boot; throws std::runtime_error with why the instance cannot vote.
Voter voter_from_env(const std::string& instanceUuid);

}  // namespace reality::acs
