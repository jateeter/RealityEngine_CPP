#include "reality/acs_vote.hpp"

#include "reality/a2a_framework.hpp"
#include "reality/kline.hpp"

#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace reality::acs {
namespace {

const char* kPolicyVersion = "re-a2a-policy-v0.1";
const std::set<std::string> kForbidden{"triggerConfig", "severity", "paging", "runbook", "sla", "slaSeconds"};
const std::set<std::string> kOps{"eq", "ne", "in", "notIn", "prefix", "exists", "absent"};
const std::set<std::string> kDispositions{"allow", "deny", "ask"};
// The hooks a per-call policy may name: A2A_FRAMEWORK_SPEC § 7's table.
const std::set<std::string> kHooks{
  "steps/sessionStart", "steps/agentTrigger", "steps/userMessage", "steps/turnStart",
  "steps/toolCallRequest", "steps/toolCallResult", "steps/agentResponse", "steps/memoryStore",
  "steps/turnEnd", "steps/sessionEnd",
  "protocols/MCP/initialize", "protocols/MCP/notifications/initialized", "protocols/MCP/ping",
  "protocols/MCP/tools/list", "protocols/MCP/resources/list", "protocols/MCP/prompts/list",
  "protocols/MCP/tools/call", "protocols/MCP/resources/read", "protocols/MCP/prompts/get",
  "protocols/MCP/notifications/resources/updated", "protocols/MCP/notifications/progress",
};

bool has(const Json& obj, const std::string& key) {
  return obj.is_object() && obj.object().count(key) > 0;
}

void pred_errors(const Json& node, const std::string& path, std::vector<std::string>& errors) {
  if (!node.is_object() || node.object().empty()) {
    errors.push_back(path + ": predicate must be a non-empty object");
    return;
  }
  for (const char* k : {"all", "any"}) {
    if (has(node, k)) {
      const Json& list = node.at(k);
      if (!list.is_array()) {
        errors.push_back(path + "." + k + ": must be a list");
        return;
      }
      for (size_t i = 0; i < list.array().size(); ++i)
        pred_errors(list.array()[i], path + "." + k + "[" + std::to_string(i) + "]", errors);
      return;
    }
  }
  if (has(node, "not")) {
    pred_errors(node.at("not"), path + ".not", errors);
    return;
  }
  const std::string field = node.at("field").as_string();
  if (field.empty()) {
    errors.push_back(path + ".field: missing string field");
  } else if (kForbidden.count(field.substr(0, field.find('.')))) {
    errors.push_back(path + ": forbidden policy field '" + field + "'");
  }
  if (!kOps.count(node.at("op").as_string())) errors.push_back(path + ".op: invalid operator");
}

const Json* lookup(const Json& ctx, const std::string& dotted) {
  const Json* cur = &ctx;
  std::stringstream parts(dotted);
  std::string part;
  while (std::getline(parts, part, '.')) {
    if (!has(*cur, part)) return nullptr;
    cur = &cur->object().at(part);
  }
  return cur;
}

bool holds(const Json& pred, const Json& ctx) {
  if (pred.at("all").is_array()) {
    for (const auto& c : pred.at("all").array())
      if (!holds(c, ctx)) return false;
    return true;
  }
  if (pred.at("any").is_array()) {
    for (const auto& c : pred.at("any").array())
      if (holds(c, ctx)) return true;
    return false;
  }
  if (has(pred, "not")) return !holds(pred.at("not"), ctx);
  const std::string op = pred.at("op").as_string();
  const Json* val = lookup(ctx, pred.at("field").as_string());
  if (op == "exists") return val != nullptr;
  if (op == "absent") return val == nullptr;
  if (!val) return false;
  const Json& target = pred.at("value");
  if (op == "eq") return kline::jcs(*val) == kline::jcs(target);
  if (op == "ne") return kline::jcs(*val) != kline::jcs(target);
  if (op == "in" || op == "notIn") {
    if (!target.is_array()) return false;
    bool in = false;
    for (const auto& t : target.array())
      if (kline::jcs(t) == kline::jcs(*val)) { in = true; break; }
    return in == (op == "in");
  }
  if (op == "prefix") {
    if (!val->is_string() || !target.is_string()) return false;
    const std::string& s = val->as_string();
    const std::string& p = target.as_string();
    return s.compare(0, p.size(), p) == 0 && s.size() >= p.size();
  }
  return false;
}

std::string read_file(const std::string& path, const char* what) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error(std::string(what) + ": cannot read " + path);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string trim(std::string s) {
  const char* ws = " \t\r\n";
  s.erase(0, s.find_first_not_of(ws));
  const auto end = s.find_last_not_of(ws);
  s.erase(end == std::string::npos ? 0 : end + 1);
  return s;
}

}  // namespace

std::vector<std::string> policy_errors(const Json& doc) {
  if (!doc.is_object()) return {"policy document must be a JSON object"};
  std::vector<std::string> errors;
  if (doc.at("policyVersion").as_string() != kPolicyVersion)
    errors.push_back(std::string("policyVersion must equal '") + kPolicyVersion + "'");
  const std::string d = doc.at("default").at("disposition").as_string();
  if (d != "allow" && d != "deny") errors.push_back("default.disposition must be 'allow' or 'deny'");
  const Json& rules = doc.at("rules");
  if (!rules.is_array()) {
    errors.push_back("'rules' must be a list");
    return errors;
  }
  for (size_t i = 0; i < rules.array().size(); ++i) {
    const Json& rule = rules.array()[i];
    const std::string at = "rules[" + std::to_string(i) + "]";
    if (!rule.is_object()) {
      errors.push_back(at + ": rule must be an object");
      continue;
    }
    if (!kHooks.count(rule.at("hook").as_string())) errors.push_back(at + ".hook: unknown hook");
    pred_errors(rule.at("when"), at + ".when", errors);
    if (!kDispositions.count(rule.at("then").at("disposition").as_string()))
      errors.push_back(at + ".then.disposition must be one of allow, deny, ask");
  }
  return errors;
}

Voter::Voter(Json policy, const std::string& keyHex, std::string instanceUuid)
    : policy_(std::move(policy)), instanceUuid_(std::move(instanceUuid)) {
  const auto errors = policy_errors(policy_);
  if (!errors.empty()) {
    std::string joined;
    for (const auto& e : errors) joined += (joined.empty() ? "" : "; ") + e;
    throw std::runtime_error("the ACS policy is refused: " + joined);
  }
  bool hex = keyHex.size() == 64;
  for (char c : keyHex) hex = hex && std::isxdigit(static_cast<unsigned char>(c));
  if (!hex) throw std::runtime_error("the ACS key must be 32 bytes as 64 hex characters");
  key_ = a2a::from_hex(keyHex);
  if (trim(instanceUuid_).empty()) throw std::runtime_error("the instance has no UUID");
  digest_ = a2a::sha256_jcs(policy_);
}

Json Voter::vote(const Json& acsVote, std::optional<VoteError>& error) const {
  if (!acsVote.is_object()) {
    error = VoteError{400, "acsVote must be an object"};
    return nullptr;
  }
  const std::string voteId = acsVote.at("voteId").as_string();
  const std::string hook = acsVote.at("hook").as_string();
  if (voteId.empty() || hook.empty()) {
    error = VoteError{400, "acsVote.voteId and acsVote.hook must be non-empty strings"};
    return nullptr;
  }
  auto obj = [&](const char* k) {
    const Json& v = acsVote.at(k);
    return v.is_object() ? v : Json(Json::Object{});
  };
  const Json ctx = Json::Object{{"hook", hook}, {"request", obj("request")}, {"metadata", obj("metadata")}, {"caller", obj("caller")}};

  // § 7.1: the first rule whose hook matches and whose `when` holds, else default.
  std::string disposition, ruleId, reason;
  bool matched = false;
  for (const auto& rule : policy_.at("rules").array()) {
    if (rule.at("hook").as_string() == hook && holds(rule.at("when"), ctx)) {
      ruleId = rule.at("id").as_string();
      disposition = rule.at("then").at("disposition").as_string();
      reason = rule.at("then").at("reason").as_string(ruleId);
      matched = true;
      break;
    }
  }
  if (!matched) {
    disposition = policy_.at("default").at("disposition").as_string();
    reason = policy_.at("default").at("reason").as_string("default");
  }

  Json::Object signedObj{
    {"voteId", voteId},
    {"instanceUuid", instanceUuid_},
    {"corpusDigest", digest_},
    {"contextDigest", a2a::sha256_jcs(ctx)},
    {"verdict", disposition == "allow" ? "allow" : "deny"},
    {"chainHash", a2a::sha256_jcs(Json::Object{{"voteId", voteId}, {"hook", hook}, {"disposition", disposition}, {"ruleId", ruleId}})},
  };
  const std::string signature = a2a::hmac_sha256_jcs(key_, Json(signedObj));
  signedObj["signature"] = signature;
  signedObj["disposition"] = disposition;
  signedObj["ruleId"] = ruleId;
  signedObj["reason"] = reason;
  return Json(std::move(signedObj));
}

Voter voter_from_env(const std::string& instanceUuid) {
  auto var = [](const char* name) {
    const char* v = std::getenv(name);
    return trim(v ? v : "");
  };
  const std::string path = var("RE_ACS_POLICY_PATH");
  const std::string keyFile = var("INSTANCE_ACS_KEY_FILE");
  if (path.empty()) throw std::runtime_error("RE_ACS_POLICY_PATH is not set");
  if (keyFile.empty()) throw std::runtime_error("INSTANCE_ACS_KEY_FILE is not set");
  Json doc;
  try {
    doc = json::parse(read_file(path, "RE_ACS_POLICY_PATH"));
  } catch (const std::exception& e) {
    throw std::runtime_error(std::string("RE_ACS_POLICY_PATH: ") + e.what());
  }
  return Voter(std::move(doc), trim(read_file(keyFile, "INSTANCE_ACS_KEY_FILE")), instanceUuid);
}

}  // namespace reality::acs
