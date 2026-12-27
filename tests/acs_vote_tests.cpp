// The ACS vote (SURFACE_SPEC 1.7.0, RealityEngine_CI#1175).
// tests/fixtures/acs-vote-golden.json is RealityEngine_CI's
// config/acs-vote-golden.json, copied: every voter is held to it.
#include "reality/acs_vote.hpp"
#include "reality/kline.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace reality;
using namespace reality::acs;

static int failures = 0;
#define CHECK(cond, what)                                                   \
  do {                                                                      \
    if (cond) std::cout << "  PASS: " << what << "\n";                     \
    else { std::cout << "  FAIL: " << what << "  (" #cond ")\n"; ++failures; } \
  } while (0)

int main() {
  std::cout << "[suite] ACS vote golden vectors\n";
  std::ifstream in("tests/fixtures/acs-vote-golden.json");
  std::stringstream ss;
  ss << in.rdbuf();
  const Json golden = json::parse(ss.str());
  Voter voter(golden.at("policy"), golden.at("key").as_string(), golden.at("instanceUuid").as_string());
  CHECK(voter.policy_digest() == golden.at("policyDigest").as_string(), "policy digest");
  for (const auto& c : golden.at("cases").array()) {
    std::optional<VoteError> err;
    const Json got = voter.vote(c.at("acsVote"), err);
    CHECK(!err && kline::jcs(got) == kline::jcs(c.at("acsVerdict")), c.at("name").as_string());
  }

  std::cout << "[suite] ACS vote refusals\n";
  const Json good = json::parse(R"({"policyVersion":"re-a2a-policy-v0.1","default":{"disposition":"deny"},"rules":[]})");
  const std::string key = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
  auto refused = [&](const std::string& k, const std::string& u) {
    try { Voter(good, k, u); return false; } catch (const std::runtime_error&) { return true; }
  };
  CHECK(refused(key, ""), "no instance UUID");
  CHECK(refused("abcd", "u"), "short key");
  const Json bad = json::parse(R"({"policyVersion":"re-a2a-policy-v0.1","default":{"disposition":"deny"},
    "rules":[{"hook":"protocols/MCP/tools/call","when":{"field":"sla.x","op":"exists"},"then":{"disposition":"modify"}}]})");
  CHECK(policy_errors(bad).size() == 2, "forbidden field and modify refused");
  Voter v(good, key, "u");
  for (const char* body : {R"("x")", R"({"hook":"h"})", R"({"voteId":"v"})"}) {
    std::optional<VoteError> err;
    v.vote(json::parse(body), err);
    CHECK(err && err->status == 400, std::string("400 for ") + body);
  }
  std::cout << (failures ? "FAILED" : "OK") << " (" << failures << " failures)\n";
  return failures ? 1 : 0;
}
