#include "reality/a2a_framework.hpp"
#include "reality/http.hpp"
#include "reality/kline.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace reality::a2a {
namespace {

long long unix_now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

const std::set<std::string>& forbidden_field_prefixes() {
  static const std::set<std::string> s{
    "triggerConfig", "severity", "paging", "runbook", "sla", "slaSeconds"
  };
  return s;
}

const std::set<std::string>& valid_ops() {
  static const std::set<std::string> s{
    "eq", "ne", "in", "notIn", "prefix", "exists", "absent"
  };
  return s;
}

const std::map<std::string, std::set<std::string>>& hook_allowed_dispositions() {
  static const std::map<std::string, std::set<std::string>> m{
    {"steps/sessionStart", {"allow", "deny"}},
    {"steps/agentTrigger", {"allow", "deny", "ask", "defer"}},
    {"steps/userMessage", {"allow", "deny", "modify", "ask"}},
    {"steps/turnStart", {"allow", "deny", "ask", "defer"}},
    {"steps/toolCallRequest", {"allow", "deny", "modify", "ask", "defer"}},
    {"steps/toolCallResult", {"allow", "deny"}},
    {"steps/agentResponse", {"allow", "deny"}},
    {"steps/memoryStore", {"allow", "deny"}},
    {"steps/turnEnd", {"allow"}},
    {"steps/sessionEnd", {"allow"}},
    {"protocols/MCP/initialize", {"allow", "deny", "ask"}},
    {"protocols/MCP/resources/list", {"allow", "deny", "ask"}},
    {"protocols/MCP/resources/read", {"allow", "deny", "ask"}},
    {"protocols/MCP/prompts/list", {"allow", "deny", "ask"}},
    {"protocols/MCP/prompts/get", {"allow", "deny", "ask"}},
    {"protocols/MCP/notifications/resources/updated", {"allow", "deny", "ask"}},
    {"protocols/MCP/notifications/progress", {"allow", "deny", "ask"}},
  };
  return m;
}

const std::set<std::string>& immutable_modify_prefixes() {
  static const std::set<std::string> s{
    "values", "sourceMappingId", "region", "ttl", "ttlMs", "target", "extension"
  };
  return s;
}

const std::set<std::string>& mutable_modify_prefixes() {
  static const std::set<std::string> s{
    "prompt", "metadata", "toolArgs"
  };
  return s;
}

std::string root_segment(const std::string& dotted) {
  const auto dot = dotted.find('.');
  return dot == std::string::npos ? dotted : dotted.substr(0, dot);
}

std::vector<std::string> split_dotted(const std::string& dotted) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= dotted.size()) {
    size_t dot = dotted.find('.', start);
    if (dot == std::string::npos) {
      parts.push_back(dotted.substr(start));
      break;
    }
    parts.push_back(dotted.substr(start, dot - start));
    start = dot + 1;
  }
  return parts;
}

void validate_predicate(const Json& node, const std::string& path, std::vector<std::string>& errors) {
  if (!node.is_object() || node.object().empty()) {
    errors.push_back(path + ": predicate must be a non-empty object");
    return;
  }
  const auto& obj = node.object();
  if (auto it = obj.find("all"); it != obj.end()) {
    if (!it->second.is_array()) {
      errors.push_back(path + ".all: must be a list");
    } else {
      const auto& arr = it->second.array();
      for (size_t i = 0; i < arr.size(); ++i) {
        validate_predicate(arr[i], path + ".all[" + std::to_string(i) + "]", errors);
      }
    }
    return;
  }
  if (auto it = obj.find("any"); it != obj.end()) {
    if (!it->second.is_array()) {
      errors.push_back(path + ".any: must be a list");
    } else {
      const auto& arr = it->second.array();
      for (size_t i = 0; i < arr.size(); ++i) {
        validate_predicate(arr[i], path + ".any[" + std::to_string(i) + "]", errors);
      }
    }
    return;
  }
  if (auto it = obj.find("not"); it != obj.end()) {
    validate_predicate(it->second, path + ".not", errors);
    return;
  }
  const std::string field = node.at("field").as_string();
  const std::string op = node.at("op").as_string();
  if (field.empty()) {
    errors.push_back(path + ".field: missing string field");
    return;
  }
  if (forbidden_field_prefixes().count(root_segment(field))) {
    errors.push_back(path + ": forbidden policy field '" + field + "' (invariant 2.3)");
  }
  if (!valid_ops().count(op)) {
    errors.push_back(path + ".op: invalid operator '" + op + "'");
  }
}

std::pair<bool, const Json*> lookup_path(const Json& payload, const std::string& dotted) {
  const Json* cur = &payload;
  for (const auto& part : split_dotted(dotted)) {
    if (!cur->is_object()) return {false, nullptr};
    auto it = cur->object().find(part);
    if (it == cur->object().end()) return {false, nullptr};
    cur = &it->second;
  }
  return {true, cur};
}

bool eval_predicate(const Json& pred, const Json& payload) {
  if (!pred.is_object()) throw std::runtime_error("predicate not object");
  const auto& obj = pred.object();
  if (auto it = obj.find("all"); it != obj.end()) {
    for (const auto& child : it->second.array()) {
      if (!eval_predicate(child, payload)) return false;
    }
    return true;
  }
  if (auto it = obj.find("any"); it != obj.end()) {
    for (const auto& child : it->second.array()) {
      if (eval_predicate(child, payload)) return true;
    }
    return false;
  }
  if (auto it = obj.find("not"); it != obj.end()) {
    return !eval_predicate(it->second, payload);
  }
  const std::string field = pred.at("field").as_string();
  if (forbidden_field_prefixes().count(root_segment(field))) {
    throw std::runtime_error("Forbidden field " + field);
  }
  const std::string op = pred.at("op").as_string();
  const auto [found, val] = lookup_path(payload, field);
  if (op == "exists") return found;
  if (op == "absent") return !found;
  if (!found || !val) return false;
  const Json& target = pred.at("value");
  if (op == "eq") return kline::jcs(*val) == kline::jcs(target);
  if (op == "ne") return kline::jcs(*val) != kline::jcs(target);
  if (op == "in") {
    if (!target.is_array()) return false;
    const std::string canonVal = kline::jcs(*val);
    for (const auto& item : target.array()) {
      if (kline::jcs(item) == canonVal) return true;
    }
    return false;
  }
  if (op == "notIn") {
    if (!target.is_array()) return false;
    const std::string canonVal = kline::jcs(*val);
    for (const auto& item : target.array()) {
      if (kline::jcs(item) == canonVal) return false;
    }
    return true;
  }
  if (op == "prefix") {
    return val->is_string() && target.is_string() &&
           val->as_string().rfind(target.as_string(), 0) == 0;
  }
  throw std::runtime_error("Unsupported operator: " + op);
}

void redact_path(Json& payload, const std::string& dotted) {
  auto parts = split_dotted(dotted);
  if (parts.empty()) return;
  Json* cur = &payload;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    if (!cur->is_object()) return;
    auto it = cur->object().find(parts[i]);
    if (it == cur->object().end()) return;
    cur = &it->second;
  }
  if (!cur->is_object()) return;
  auto it = cur->object().find(parts.back());
  if (it != cur->object().end()) {
    it->second = Json(std::string("[REDACTED]"));
  }
}

Json make_deny_record(const std::string& hook,
                      const std::string& reason,
                      const std::string& digest,
                      const std::string& requestId,
                      const std::string& sessionId,
                      const Json& clock) {
  return Json::Object{
    {"hook", hook},
    {"disposition", "deny"},
    {"reason", reason},
    {"policyDigest", digest},
    {"requestId", requestId},
    {"sessionId", sessionId},
    {"clock", clock},
  };
}

std::string lower_ascii(std::string s) {
  for (char& ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (c >= 'A' && c <= 'Z') {
      ch = static_cast<char>(c + 32);
    }
  }
  return s;
}

std::string trim_ascii(std::string s) {
  const auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return "";
  const auto last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

std::string json_string_or_fallback(const Json& obj, const char* key, const std::string& fallback) {
  const Json& v = obj.at(key);
  if (v.is_string() && !v.as_string().empty()) return v.as_string();
  return fallback;
}

} // namespace

// ── K8 Crypto & Audit Chain ─────────────────────────────────────────────────

std::string to_lower_hex(const std::vector<uint8_t>& bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[(b >> 4) & 0xF]);
    out.push_back(kHex[b & 0xF]);
  }
  return out;
}

std::vector<uint8_t> from_hex(const std::string& hex) {
  std::string cleaned;
  cleaned.reserve(hex.size());
  for (unsigned char c : hex) {
    if (!std::isspace(c)) cleaned.push_back(static_cast<char>(c));
  }
  if (cleaned.size() % 2 != 0) throw std::runtime_error("Invalid hex string length");
  std::vector<uint8_t> out;
  out.reserve(cleaned.size() / 2);
  auto nibble = [](char c) -> uint8_t {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
    if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + (c - 'A'));
    throw std::runtime_error("Invalid hex character");
  };
  for (size_t i = 0; i < cleaned.size(); i += 2) {
    out.push_back(static_cast<uint8_t>((nibble(cleaned[i]) << 4) | nibble(cleaned[i + 1])));
  }
  return out;
}

std::vector<uint8_t> sha256_raw(const std::string& bytes) {
  std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
  unsigned int outLen = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), out.data(), &outLen, EVP_sha256(), nullptr) != 1) {
    throw std::runtime_error("EVP_Digest(SHA256) failed");
  }
  out.resize(outLen);
  return out;
}

std::string sha256_jcs(const Json& value) {
  return kline::sha256_hex(kline::jcs(value));
}

std::vector<uint8_t> random_bytes(size_t len) {
  std::vector<uint8_t> out(len);
  if (len > 0 && RAND_bytes(out.data(), static_cast<int>(len)) != 1) {
    throw std::runtime_error("RAND_bytes failed");
  }
  return out;
}

std::vector<uint8_t> hmac_sha256_raw(const std::vector<uint8_t>& key, const std::string& msg) {
  std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
  unsigned int outLen = 0;
  if (!HMAC(EVP_sha256(),
            key.data(),
            static_cast<int>(key.size()),
            reinterpret_cast<const unsigned char*>(msg.data()),
            msg.size(),
            out.data(),
            &outLen)) {
    throw std::runtime_error("HMAC(SHA256) failed");
  }
  out.resize(outLen);
  return out;
}

std::string hmac_sha256_jcs(const std::vector<uint8_t>& key, const Json& value) {
  return to_lower_hex(hmac_sha256_raw(key, kline::jcs(value)));
}

bool constant_time_hex_equal(const std::string& a, const std::string& b) {
  std::string al = lower_ascii(a);
  std::string bl = lower_ascii(b);
  if (al.size() != bl.size()) return false;
  return CRYPTO_memcmp(al.data(), bl.data(), al.size()) == 0;
}

std::vector<uint8_t> hkdf_sha256(const std::vector<uint8_t>& ikm,
                                 const std::string& info,
                                 size_t length,
                                 const std::vector<uint8_t>& salt) {
  std::vector<uint8_t> actualSalt = salt.empty() ? std::vector<uint8_t>(32, 0) : salt;
  std::string ikmStr(reinterpret_cast<const char*>(ikm.data()), ikm.size());
  std::vector<uint8_t> prk = hmac_sha256_raw(actualSalt, ikmStr);

  std::vector<uint8_t> okm;
  okm.reserve(length + 32);
  std::vector<uint8_t> prev;
  uint8_t counter = 1;
  while (okm.size() < length) {
    std::string input;
    input.reserve(prev.size() + info.size() + 1);
    input.append(reinterpret_cast<const char*>(prev.data()), prev.size());
    input.append(info);
    input.push_back(static_cast<char>(counter));
    prev = hmac_sha256_raw(prk, input);
    okm.insert(okm.end(), prev.begin(), prev.end());
    ++counter;
  }
  okm.resize(length);
  return okm;
}

std::vector<uint8_t> derive_session_key(const std::vector<uint8_t>& masterKey,
                                        const std::string& sessionId) {
  return hkdf_sha256(masterKey, std::string(kReA2aVersion) + ":session:" + sessionId, 32);
}

std::string sign_instance_verdict(const std::vector<uint8_t>& instanceKey, const Json& votePayload) {
  Json canonicalTuple = Json::Object{
    {"voteId", votePayload.at("voteId")},
    {"instanceUuid", votePayload.at("instanceUuid")},
    {"corpusDigest", votePayload.at("corpusDigest")},
    {"contextDigest", votePayload.at("contextDigest")},
    {"verdict", votePayload.at("verdict")},
    {"chainHash", votePayload.at("chainHash")},
  };
  return hmac_sha256_jcs(instanceKey, canonicalTuple);
}

bool verify_instance_verdict(const std::vector<uint8_t>& instanceKey,
                             const Json& votePayload,
                             const std::string& signatureHex) {
  const std::string expected = sign_instance_verdict(instanceKey, votePayload);
  return constant_time_hex_equal(expected, signatureHex);
}

Json build_audit_chain(const Json::Array& steps, const std::vector<uint8_t>* sessionKey) {
  Json::Array chain;
  std::string prevHash = kGenesisPrevHash;
  for (size_t seq = 0; seq < steps.size(); ++seq) {
    const Json& step = steps[seq];
    const std::string reqHash = sha256_jcs(step.at("requestPayload"));
    Json entryVal = step.at("entry").is_object() ? step.at("entry") : Json(Json::Object{});
    Json record = Json::Object{
      {"seq", static_cast<double>(seq)},
      {"prevHash", prevHash},
      {"requestHash", reqHash},
      {"hook", step.at("hook")},
      {"disposition", step.at("disposition")},
      {"reason", step.at("reason").is_string() ? step.at("reason") : Json(std::string(""))},
      {"policyDigest", step.at("policyDigest")},
      {"klineRef", step.at("klineRef")},
      {"clock", step.at("clock")},
      {"entry", entryVal},
    };
    const std::string chainHash = sha256_jcs(record);
    Json::Object fullObj = record.object();
    fullObj["chainHash"] = chainHash;
    if (sessionKey != nullptr) {
      fullObj["signature"] = hmac_sha256_jcs(*sessionKey, record);
    }
    chain.emplace_back(std::move(fullObj));
    prevHash = chainHash;
  }
  return Json(chain);
}

std::vector<std::string> verify_audit_chain(const Json::Array& entries,
                                            const std::vector<uint8_t>* sessionKey) {
  std::vector<std::string> errors;
  std::string expectedPrev = kGenesisPrevHash;
  for (size_t idx = 0; idx < entries.size(); ++idx) {
    const Json& item = entries[idx];
    if (!item.at("seq").is_number() || static_cast<size_t>(item.at("seq").as_number()) != idx) {
      errors.push_back("entry[" + std::to_string(idx) + "]: sequence mismatch");
    }
    if (item.at("prevHash").as_string() != expectedPrev) {
      errors.push_back("entry[" + std::to_string(idx) + "]: prevHash mismatch");
    }
    Json::Object coreObj;
    for (const char* k : {"seq", "prevHash", "requestHash", "hook", "disposition",
                          "reason", "policyDigest", "klineRef", "clock", "entry"}) {
      if (item.is_object() && item.object().count(k)) {
        coreObj[k] = item.at(k);
      }
    }
    Json core(coreObj);
    const std::string computedChainHash = sha256_jcs(core);
    if (item.at("chainHash").as_string() != computedChainHash) {
      errors.push_back("entry[" + std::to_string(idx) + "]: chainHash mismatch");
    }
    if (sessionKey != nullptr) {
      const std::string sig = item.at("signature").as_string();
      const std::string expectedSig = hmac_sha256_jcs(*sessionKey, core);
      if (!constant_time_hex_equal(sig, expectedSig)) {
        errors.push_back("entry[" + std::to_string(idx) + "]: invalid HMAC signature");
      }
    }
    expectedPrev = computedChainHash;
  }
  return errors;
}

// ── K7 Governance Policy Evaluator ──────────────────────────────────────────

std::vector<std::string> validate_policy(const Json& policy, bool allowRuntimeModifyCheck) {
  std::vector<std::string> errors;
  if (!policy.is_object()) {
    return {"policy document must be a JSON object"};
  }
  if (policy.at("policyVersion").as_string() != kPolicyVersion) {
    errors.push_back(std::string("policyVersion must equal '") + kPolicyVersion + "'");
  }
  const Json& def = policy.at("default");
  if (!def.is_object()) {
    errors.push_back("missing mandatory 'default' block (policy must be total)");
  } else {
    const std::string dDisp = def.at("disposition").as_string();
    if (dDisp != "allow" && dDisp != "deny") {
      errors.push_back("default.disposition must be 'allow' or 'deny'");
    }
  }
  const Json& rules = policy.at("rules");
  if (!rules.is_array()) {
    errors.push_back("'rules' must be a list");
    return errors;
  }
  const auto& allowedByHook = hook_allowed_dispositions();
  for (size_t idx = 0; idx < rules.array().size(); ++idx) {
    const std::string prefix = "rules[" + std::to_string(idx) + "]";
    const Json& rule = rules.array()[idx];
    if (!rule.is_object()) {
      errors.push_back(prefix + ": rule must be an object");
      continue;
    }
    const std::string hook = rule.at("hook").as_string();
    auto hookIt = allowedByHook.find(hook);
    if (hookIt == allowedByHook.end()) {
      errors.push_back(prefix + ".hook: unknown hook '" + hook + "'");
    }
    validate_predicate(rule.at("when"), prefix + ".when", errors);
    const Json& then = rule.at("then");
    if (!then.is_object()) {
      errors.push_back(prefix + ".then: must be an object");
      continue;
    }
    const std::string disp = then.at("disposition").as_string();
    if (hookIt != allowedByHook.end() && !hookIt->second.count(disp)) {
      if (!(allowRuntimeModifyCheck && disp == "modify")) {
        errors.push_back(prefix + ".then.disposition: '" + disp + "' not allowed on '" + hook + "'");
      }
    }
    if (disp == "modify" && !allowRuntimeModifyCheck && then.at("redact").is_array()) {
      for (const auto& redactItem : then.at("redact").array()) {
        const std::string redactPath = redactItem.as_string();
        const std::string root = root_segment(redactPath);
        if (immutable_modify_prefixes().count(root) || !mutable_modify_prefixes().count(root)) {
          errors.push_back(prefix + ".then.redact: path '" + redactPath + "' violates modify invariance");
        }
      }
    }
  }
  return errors;
}

std::string policy_digest(const Json& policy) {
  return sha256_jcs(policy);
}

EvalResult evaluate_policy(const std::optional<Json>& policy,
                           const std::string& hook,
                           const Json& payload,
                           const Json* clockPtr,
                           ReplayCache* replayCache,
                           std::optional<long long> nowMs,
                           long long skewMs,
                           long long deferMaxMs,
                           const std::string& simulateError) {
  const Json effectiveClock = clockPtr
    ? *clockPtr
    : Json(Json::Object{{"instance", "test-instance"}, {"lamport", 1}, {"step", 0}});
  const Json& req = payload.at("request");
  std::string requestId = json_string_or_fallback(
    req.is_object() ? req : payload, "requestId",
    json_string_or_fallback(payload, "requestId", "missing-request-id"));
  std::string sessionId = json_string_or_fallback(
    req.is_object() ? req : payload, "sessionId",
    json_string_or_fallback(payload, "sessionId", "missing-session-id"));
  Json effectivePayload = payload;

  if (!policy.has_value()) {
    return {
      make_deny_record(hook, "missing_policy_fail_closed", std::string(64, '0'),
                       requestId, sessionId, effectiveClock),
      effectivePayload,
    };
  }

  const std::string digest = policy_digest(*policy);
  if (!simulateError.empty()) {
    return {
      make_deny_record(hook, simulateError, digest, requestId, sessionId, effectiveClock),
      effectivePayload,
    };
  }

  if (!validate_policy(*policy, true).empty()) {
    return {
      make_deny_record(hook, "invalid_policy_fail_closed", digest, requestId, sessionId, effectiveClock),
      effectivePayload,
    };
  }

  if (replayCache != nullptr) {
    const Json& reqObj = req.is_object() ? req : payload;
    const std::string nonce = reqObj.at("nonce").as_string();
    const Json& ts = reqObj.at("timestampMs");
    if (nowMs.has_value() && ts.is_number()) {
      const long long diff = std::llabs(*nowMs - static_cast<long long>(ts.as_number()));
      if (diff > skewMs) {
        return {
          make_deny_record(hook, "clock_skew", digest, requestId, sessionId, effectiveClock),
          effectivePayload,
        };
      }
    }
    const std::string reqKey = sessionId + ":" + requestId;
    const std::string nonceKey = sessionId + ":" + nonce;
    if (replayCache->requestIds.count(reqKey) ||
        (!nonce.empty() && replayCache->nonces.count(nonceKey))) {
      return {
        make_deny_record(hook, "replay_detected", digest, requestId, sessionId, effectiveClock),
        effectivePayload,
      };
    }
    replayCache->requestIds.insert(reqKey);
    if (!nonce.empty()) replayCache->nonces.insert(nonceKey);
  }

  std::optional<Json> matchedThen;
  try {
    for (const auto& rule : policy->at("rules").array()) {
      if (rule.at("hook").as_string() != hook) continue;
      if (eval_predicate(rule.at("when"), effectivePayload)) {
        matchedThen = rule.at("then");
        break;
      }
    }
  } catch (const std::exception&) {
    return {
      make_deny_record(hook, "evaluation_error_fail_closed", digest, requestId, sessionId, effectiveClock),
      effectivePayload,
    };
  }

  const Json decisionSrc = matchedThen.has_value() ? *matchedThen : policy->at("default");
  const std::string disposition = decisionSrc.at("disposition").as_string();
  const std::string reason = decisionSrc.at("reason").as_string();

  const auto& allowedMap = hook_allowed_dispositions();
  auto hookIt = allowedMap.find(hook);
  const bool modifyAllowed = hookIt != allowedMap.end() && hookIt->second.count("modify") > 0;

  if (disposition == "modify") {
    if (!modifyAllowed) {
      return {
        make_deny_record(hook, "modify_unsupported", digest, requestId, sessionId, effectiveClock),
        effectivePayload,
      };
    }
    if (decisionSrc.at("redact").is_array()) {
      for (const auto& redactItem : decisionSrc.at("redact").array()) {
        const std::string redactPath = redactItem.as_string();
        const std::string root = root_segment(redactPath);
        if (immutable_modify_prefixes().count(root) || !mutable_modify_prefixes().count(root)) {
          return {
            make_deny_record(hook, "modify_immutable_field_refused", digest, requestId, sessionId, effectiveClock),
            effectivePayload,
          };
        }
        redact_path(effectivePayload, redactPath);
      }
    }
  }

  Json::Object rec{
    {"hook", hook},
    {"disposition", disposition},
    {"reason", reason},
    {"policyDigest", digest},
    {"requestId", requestId},
    {"sessionId", sessionId},
    {"clock", effectiveClock},
  };
  if (disposition == "defer") {
    const long long rawDefer = decisionSrc.at("deferMs").is_number()
      ? static_cast<long long>(decisionSrc.at("deferMs").as_number())
      : deferMaxMs;
    rec["deferMs"] = static_cast<double>(std::min(rawDefer, deferMaxMs));
  }
  return {Json(rec), effectivePayload};
}

// ── In-Process K2 A2A Service ───────────────────────────────────────────────

A2AService::A2AService(std::string instanceUuid, int listenPort)
  : instanceUuid_(std::move(instanceUuid)), listenPort_(listenPort) {
  load_from_env();
}

Json A2AService::default_policy() {
  return Json::Object{
    {"policyVersion", kPolicyVersion},
    {"default", Json::Object{{"disposition", "allow"}, {"reason", "default-allow"}}},
    {"rules", Json::Array{
      Json::Object{
        {"id", "ask-trigger-approval"},
        {"hook", "steps/agentTrigger"},
        {"when", Json::Object{
          {"field", "extension.dispatch.requiresApproval"},
          {"op", "eq"},
          {"value", true},
        }},
        {"then", Json::Object{
          {"disposition", "ask"},
          {"reason", "requires-distinct-approver"},
        }},
      },
      Json::Object{
        {"id", "ask-explicit-approval"},
        {"hook", "steps/userMessage"},
        {"when", Json::Object{
          {"field", "extension.dispatch.requiresApproval"},
          {"op", "eq"},
          {"value", true},
        }},
        {"then", Json::Object{
          {"disposition", "ask"},
          {"reason", "requires-distinct-approver"},
        }},
      },
      Json::Object{
        {"id", "ask-explicit-tool-approval"},
        {"hook", "steps/toolCallRequest"},
        {"when", Json::Object{
          {"field", "extension.dispatch.requiresApproval"},
          {"op", "eq"},
          {"value", true},
        }},
        {"then", Json::Object{
          {"disposition", "ask"},
          {"reason", "requires-distinct-approver"},
        }},
      },
    }},
  };
}

void A2AService::load_from_env() {
  if (const char* en = std::getenv("RE_A2A_ENABLED"); en && *en) {
    const std::string v = lower_ascii(en);
    if (v == "false" || v == "0" || v == "off" || v == "no") enabled_ = false;
  }

  if (const char* keyFile = std::getenv("RE_A2A_SIGNING_KEY_FILE"); keyFile && *keyFile) {
    try {
      std::ifstream in(keyFile, std::ios::binary);
      if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string raw = ss.str();
        const std::string trimmed = trim_ascii(raw);
        if (trimmed.size() == 64 &&
            std::all_of(trimmed.begin(), trimmed.end(),
                        [](unsigned char c) { return std::isxdigit(c) != 0; })) {
          masterKey_ = from_hex(trimmed);
        } else if (!raw.empty()) {
          masterKey_ = sha256_raw(raw);
        }
      }
    } catch (...) {
      masterKey_.clear();
    }
  }
  if (masterKey_.empty()) {
    masterKey_ = random_bytes(32);
  }

  if (const char* polPath = std::getenv("RE_A2A_POLICY_PATH"); polPath && *polPath) {
    try {
      std::ifstream in(polPath);
      if (!in) {
        policy_.reset();
        policyError_ = std::string("Cannot open RE_A2A_POLICY_PATH: ") + polPath;
        policyDigest_.clear();
      } else {
        std::ostringstream ss;
        ss << in.rdbuf();
        Json parsed = json::parse(ss.str());
        auto errs = validate_policy(parsed, false);
        if (!errs.empty()) {
          policy_.reset();
          policyError_ = errs.front();
          policyDigest_.clear();
        } else {
          policy_ = parsed;
          policyError_.clear();
          policyDigest_ = policy_digest(*policy_);
        }
      }
    } catch (const std::exception& e) {
      policy_.reset();
      policyError_ = e.what();
      policyDigest_.clear();
    }
  } else {
    set_policy(default_policy());
  }

  load_directory();
}

void A2AService::load_directory(const std::string& explicitPath) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!explicitPath.empty()) {
    directoryPath_ = explicitPath;
  } else {
    const char* dirEnv = std::getenv("RE_A2A_DIRECTORY_PATH");
    const char* intEnv = std::getenv("INTEGRATIONS_CONFIG");
    directoryPath_ = (dirEnv && *dirEnv)
      ? std::string(dirEnv)
      : ((intEnv && *intEnv) ? std::string(intEnv) : std::string("config/integrations.json"));
  }
  directoryAgents_.clear();
  directoryAgentCount_ = 0;
  try {
    std::ifstream in(directoryPath_);
    if (!in) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    Json doc = json::parse(ss.str());
    if (!doc.is_object()) return;

    auto insertAgent = [&](const std::string& id, const Json& entry) {
      if (id.empty()) return;
      directoryAgents_[id] = entry;
    };

    if (doc.at("a2a").is_object() && doc.at("a2a").at("agents").is_object()) {
      for (const auto& [k, v] : doc.at("a2a").at("agents").object()) {
        insertAgent(k, v);
      }
    }
    const Json& agents = doc.at("a2aAgents");
    if (agents.is_object()) {
      for (const auto& [k, v] : agents.object()) {
        insertAgent(k, v);
      }
    } else if (agents.is_array()) {
      for (const auto& item : agents.array()) {
        if (!item.is_object()) continue;
        std::string id = json_string_or_fallback(item, "id", json_string_or_fallback(item, "name", ""));
        insertAgent(id, item);
      }
    }
    if (doc.at("integrations").is_array()) {
      for (const auto& item : doc.at("integrations").array()) {
        if (!item.is_object()) continue;
        if (item.at("kind").as_string() == "a2a" || directoryAgents_.empty()) {
          if (item.at("kind").as_string() == "a2a") {
            std::string id = json_string_or_fallback(item, "id", "");
            insertAgent(id, item);
          }
        }
      }
    }
    directoryAgentCount_ = directoryAgents_.size();
  } catch (...) {
    directoryAgents_.clear();
    directoryAgentCount_ = 0;
  }
}

std::optional<Json> A2AService::resolve_agent(const std::string& agentId) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = directoryAgents_.find(agentId);
  if (it == directoryAgents_.end()) return std::nullopt;
  return it->second;
}

void A2AService::record_disposition_metric_locked(const std::string& disposition) {
  if (disposition == "allow") ++decisionsAllow_;
  else if (disposition == "deny") ++decisionsDeny_;
  else if (disposition == "ask") ++decisionsAsk_;
}

bool A2AService::is_non_neg_int(const Json& val) {
  if (!val.is_number() || val.is_bool()) return false;
  const double d = val.as_number();
  return std::isfinite(d) && d >= 0.0 && std::floor(d) == d;
}

std::string A2AService::validate_frame_profile(const Json& ext) {
  if (!ext.is_object()) return "re-a2a-v0.1 extension must be a JSON object";
  const Json& profile = ext.at("profile");
  bool hasFrameProfile = false;
  if (!profile.is_null()) {
    if (!profile.is_array()) return "Invalid extension profile list";
    for (const auto& p : profile.array()) {
      if (!p.is_string() || (p.as_string() != "dispatch" && p.as_string() != "frame")) {
        return "Invalid extension profile list";
      }
      if (p.as_string() == "frame") hasFrameProfile = true;
    }
  }
  const Json& frame = ext.at("frame");
  if (hasFrameProfile && !frame.is_object()) {
    return "Extension profile declares 'frame' without frame object";
  }
  if (!frame.is_object()) return "";
  // Support compact unit test fixtures using {"generation": N, "echo": ...} alongside full §6.3 frame objects.
  if (frame.object().count("assetId") || frame.object().count("continuation") || hasFrameProfile) {
    const std::string assetId = json_string_or_fallback(frame, "assetId", "");
    if (assetId.empty()) return "frame.assetId is required";
    const Json& cont = frame.at("continuation");
    if (!cont.is_object()) return "frame.continuation object is required";
    if (json_string_or_fallback(cont, "continuationId", "").empty()) {
      return "frame.continuation.continuationId is required";
    }
    if (cont.object().count("generation")) {
      if (!is_non_neg_int(cont.at("generation"))) return "frame.continuation.generation must be a non-negative integer";
    } else if (hasFrameProfile) {
      return "frame.continuation.generation must be a non-negative integer";
    }
    for (const char* refKey : {"documents", "upstreamRefs"}) {
      if (!frame.object().count(refKey) || frame.at(refKey).is_null()) continue;
      if (!frame.at(refKey).is_array()) return std::string("frame.") + refKey + " must be a list";
      for (const auto& ref : frame.at(refKey).array()) {
        if (!ref.is_object()) return std::string("frame.") + refKey + " entry must be an object";
        for (const char* reqKey : {"uri", "revision", "sha256"}) {
          if (json_string_or_fallback(ref, reqKey, "").empty()) {
            return std::string("frame.") + refKey + " entry missing required " + reqKey;
          }
        }
      }
    }
    const Json& resumableBy = cont.at("resumableBy").is_array() ? cont.at("resumableBy") : frame.at("resumableBy");
    const std::string principal = ext.at("dispatch").is_object()
      ? json_string_or_fallback(ext.at("dispatch"), "principal", "")
      : "";
    if (!principal.empty()) {
      if (resumableBy.is_array()) {
        bool ok = false;
        for (const auto& r : resumableBy.array()) {
          if (r.is_string() && r.as_string() == principal) { ok = true; break; }
        }
        if (!ok) return "principal_not_resumable";
      }
      const std::string action = json_string_or_fallback(frame, "action", "");
      if ((action == "approve" || action == "record" || action == "publish") &&
          principal.rfind("agent:", 0) == 0) {
        return "principal_not_resumable";
      }
    }
  }
  return "";
}

void A2AService::set_policy(const Json& policy) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto errs = validate_policy(policy, false);
  if (!errs.empty()) {
    policy_.reset();
    policyError_ = errs.front();
    policyDigest_.clear();
    return;
  }
  policy_ = policy;
  policyError_.clear();
  policyDigest_ = policy_digest(*policy_);
}

std::string A2AService::current_policy_digest() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return policyDigest_;
}

std::vector<uint8_t> A2AService::master_key() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return masterKey_;
}

Json A2AService::agent_card(const std::string& baseUrl) const {
  const std::string url = baseUrl.empty()
    ? ("https://127.0.0.1:" + std::to_string(listenPort_))
    : baseUrl;
  return Json::Object{
    {"name", "RealityEngine Perception Engine (C++)"},
    {"description", "Governed RealityEngine A2A v1.0.1 / OWASP ACS 0.1.5 perception endpoint"},
    {"url", url},
    {"version", kA2aVersion},
    {"protocolVersion", "1.0"},
    {"instanceUuid", instanceUuid_},
    {"capabilities", Json::Object{
      {"streaming", false},
      {"pushNotifications", false},
      {"extensions", Json::Array{
        Json::Object{
          {"uri", kExtensionUri},
          {"description", "RealityEngine re-a2a-v0.1 frame, governance, and audit extension"},
          {"required", true},
        },
      }},
    }},
    {"defaultInputModes", Json::Array{std::string("application/json")}},
    {"defaultOutputModes", Json::Array{std::string("application/json")}},
    {"skills", Json::Array{
      Json::Object{
        {"id", "perception-dispatch"},
        {"name", "Perception Dispatch & Ingress"},
        {"description", "Governed A2A dispatch and completion ingress"},
      },
    }},
  };
}

Json A2AService::status_json() const {
  std::lock_guard<std::mutex> lock(mutex_);
  Json::Array agentIds;
  for (const auto& [aid, _] : directoryAgents_) {
    agentIds.emplace_back(aid);
  }
  Json::Object out{
    {"participation", enabled_ ? "active" : "not-active"},
    {"enabled", enabled_},
    {"reA2aVersion", kReA2aVersion},
    {"a2aVersion", kA2aVersion},
    {"acsVersion", kAcsVersion},
    {"policyDigest", policyDigest_.empty() ? Json(nullptr) : Json(policyDigest_)},
    {"directory", Json::Object{
      {"path", directoryPath_},
      {"agentCount", static_cast<double>(directoryAgentCount_)},
      {"agents", Json(agentIds)},
    }},
    {"openSessions", static_cast<double>(sessionChains_.size())},
    {"telemetry", Json::Object{
      {"dispatchesTotal", static_cast<double>(dispatchesTotal_)},
      {"decisionsAllow", static_cast<double>(decisionsAllow_)},
      {"decisionsDeny", static_cast<double>(decisionsDeny_)},
      {"decisionsAsk", static_cast<double>(decisionsAsk_)},
      {"mcpCallsTotal", static_cast<double>(mcpCallsTotal_)},
      {"commitsAllowed", static_cast<double>(commitsAllowed_)},
      {"commitsDenied", static_cast<double>(commitsDenied_)},
      {"dispatchesDelivered", static_cast<double>(dispatchesDelivered_)},
      {"dispatchesParked", static_cast<double>(dispatchesParked_)},
      {"dispatchesFailed", static_cast<double>(dispatchesFailed_)},
      {"ingressTotal", static_cast<double>(ingressTotal_)},
      {"ingressCommitted", static_cast<double>(ingressCommitted_)},
    }},
    {"agbom", Json::Object{
      {"reA2aVersion", kReA2aVersion},
      {"a2aVersion", kA2aVersion},
      {"acsVersion", kAcsVersion},
      {"policyDigest", policyDigest_.empty() ? Json(nullptr) : Json(policyDigest_)},
      {"directoryAgents", Json(agentIds)},
      {"mcpWrapped", true},
      {"boundaryTlsProfile", "re-transport-2026.11"},
      // The negotiated protocol, beside the transport profile id above.
      {"tlsProfile", "TLSv1.3"},
    }},
    {"instanceUuid", instanceUuid_},
  };
  // Present only when a configured policy failed to load, never null (#1226).
  if (!policyError_.empty()) out["policyError"] = policyError_;
  return Json(out);
}

Json A2AService::list_asks(const std::string& statusFilter) const {
  std::lock_guard<std::mutex> lock(mutex_);
  Json::Array items;
  for (const auto& id : askOrder_) {
    auto it = asks_.find(id);
    if (it == asks_.end()) continue;
    if (!statusFilter.empty() && it->second.at("status").as_string() != statusFilter) continue;
    items.push_back(it->second);
  }
  return Json::Object{{"asks", Json(items)}};
}

Json A2AService::append_session_audit_locked(const std::string& sessionId,
                                             const std::string& hook,
                                             const Json& requestPayload,
                                             const Json& decision,
                                             const Json& clock) {
  auto& chain = sessionChains_[sessionId];
  const size_t seq = chain.size();
  const std::string prevHash = chain.empty()
    ? std::string(kGenesisPrevHash)
    : chain.back().at("chainHash").as_string();
  const std::string reqHash = sha256_jcs(requestPayload);
  Json record = Json::Object{
    {"seq", static_cast<double>(seq)},
    {"prevHash", prevHash},
    {"requestHash", reqHash},
    {"hook", hook},
    {"disposition", decision.at("disposition")},
    {"reason", decision.at("reason").is_string() ? decision.at("reason") : Json(std::string(""))},
    {"policyDigest", decision.at("policyDigest")},
    {"klineRef", Json(nullptr)},
    {"clock", clock},
    {"entry", Json::Object{{"requestId", decision.at("requestId")}}},
  };
  const std::string chainHash = sha256_jcs(record);
  const std::vector<uint8_t> sessionKey = derive_session_key(masterKey_, sessionId);
  Json::Object fullObj = record.object();
  fullObj["chainHash"] = chainHash;
  fullObj["signature"] = hmac_sha256_jcs(sessionKey, record);
  Json entry(fullObj);
  chain.push_back(entry);
  return entry;
}

namespace {

bool is_word_ascii(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_b64u_ascii(unsigned char c) {
  return is_word_ascii(c) || c == '-';
}

bool contains_compact_jwt(const std::string& s) {
  const size_t n = s.size();
  for (size_t i = 0; i + 7 < n; ++i) {
    if (s[i] != 'e' || s[i + 1] != 'y' || s[i + 2] != 'J') continue;
    if (i > 0 && is_word_ascii(static_cast<unsigned char>(s[i - 1]))) continue;
    size_t p = i + 3;
    const size_t p1Start = p;
    while (p < n && is_b64u_ascii(static_cast<unsigned char>(s[p]))) ++p;
    if (p == p1Start || p >= n || s[p] != '.') continue;
    ++p;
    const size_t p2Start = p;
    while (p < n && is_b64u_ascii(static_cast<unsigned char>(s[p]))) ++p;
    if (p == p2Start || p >= n || s[p] != '.') continue;
    ++p;
    const size_t p3Start = p;
    while (p < n && is_b64u_ascii(static_cast<unsigned char>(s[p]))) ++p;
    if (p == p3Start) continue;
    if (p == n || !is_b64u_ascii(static_cast<unsigned char>(s[p]))) return true;
  }
  return false;
}

bool is_forbidden_extension_key(const std::string& kl) {
  static const std::set<std::string> kForbidden{
    "token", "bearertoken", "bearer_token", "bearer-token",
    "accesstoken", "access_token", "access-token", "authorization",
    "aauthtoken", "aauth_token", "aauth-token",
    "aauthaccess", "aauth_access", "aauth-access",
    "signature-key", "signaturekey", "signature_key",
    "signature-input", "signatureinput", "signature_input",
    "privatekey", "private_key",
  };
  return kForbidden.count(kl) > 0;
}

} // namespace

bool A2AService::contains_forbidden_token_key(const Json& node) {
  if (node.is_string()) {
    const std::string& s = node.as_string();
    if (contains_compact_jwt(s)) return true;
    const std::string low = lower_ascii(s);
    return low.find("bearer ") != std::string::npos || low.find("sig=jwt;") != std::string::npos;
  }
  if (node.is_array()) {
    for (const auto& item : node.array()) {
      if (contains_forbidden_token_key(item)) return true;
    }
    return false;
  }
  if (!node.is_object()) return false;
  const auto& obj = node.object();
  if (obj.count("kty") > 0 && obj.count("d") > 0) return true;
  for (const auto& [k, v] : obj) {
    if (is_forbidden_extension_key(lower_ascii(k))) {
      return true;
    }
    if (contains_forbidden_token_key(v)) return true;
  }
  return false;
}

std::optional<std::string> A2AService::header_ci(const std::map<std::string, std::string>& headers,
                                                 const std::string& targetLower) {
  for (const auto& [k, v] : headers) {
    if (lower_ascii(k) == targetLower) return v;
  }
  return std::nullopt;
}

Json A2AService::jsonrpc_error(const Json& id, int code, const std::string& message, const Json& data) {
  Json::Object err{
    {"code", static_cast<double>(code)},
    {"message", message},
  };
  if (!data.is_null()) err["data"] = data;
  return Json::Object{
    {"jsonrpc", "2.0"},
    {"id", id},
    {"error", Json(err)},
  };
}

Json A2AService::jsonrpc_ok(const Json& id, const Json& result) {
  return Json::Object{
    {"jsonrpc", "2.0"},
    {"id", id},
    {"result", result},
  };
}

std::pair<int, Json> A2AService::resolve_ask(const std::string& askId,
                                             const Json& body,
                                             const DispatchStatusCallback& onDispatchStatus) {
  if (!body.is_object()) {
    return {400, Json::Object{{"error", "ask resolution body must be a JSON object"}}};
  }
  const std::string decision = body.at("decision").as_string();
  const std::string approver = body.at("approver").as_string();
  const std::string resReason = body.at("reason").as_string();
  if ((decision != "approve" && decision != "deny") || approver.empty()) {
    return {400, Json::Object{{"error", "decision ('approve'|'deny') and non-empty approver are required"}}};
  }

  Json updatedAsk;
  std::string dispatchId;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = asks_.find(askId);
    if (it == asks_.end()) {
      return {404, Json::Object{{"error", "Ask not found"}}};
    }
    Json& ask = it->second;
    if (ask.at("status").as_string() != "pending") {
      return {409, Json::Object{{"error", "Ask already resolved"}}};
    }
    const std::string preparer = ask.at("preparer").as_string();
    if (approver == preparer) {
      return {403, Json::Object{{"error", "approver must differ from preparer"}}};
    }
    const long long now = unix_now_ms();
    ask.object()["status"] = decision == "approve" ? "approved" : "denied";
    ask.object()["approver"] = approver;
    ask.object()["resolvedAt"] = static_cast<double>(now);
    if (!resReason.empty()) ask.object()["resolutionReason"] = resReason;

    const std::string sessionId = ask.at("sessionId").as_string();
    dispatchId = ask.at("dispatchId").as_string();
    const long long seq = ++sequenceCounter_;
    const Json clock = Json::Object{
      {"instance", instanceUuid_},
      {"lamport", static_cast<double>(seq)},
      {"step", static_cast<double>(seq)},
    };
    const Json govRec = Json::Object{
      {"hook", "steps/askResolution"},
      {"disposition", decision == "approve" ? "allow" : "deny"},
      {"reason", resReason.empty() ? decision : resReason},
      {"policyDigest", policyDigest_.empty() ? std::string(64, '0') : policyDigest_},
      {"requestId", askId},
      {"sessionId", sessionId},
      {"clock", clock},
    };
    append_session_audit_locked(sessionId, "steps/askResolution", body, govRec, clock);
    updatedAsk = ask;
  }

  if (onDispatchStatus && !dispatchId.empty()) {
    onDispatchStatus(dispatchId, decision == "approve" ? "unparked" : "failed");
  }
  return {200, Json::Object{{"success", true}, {"ask", updatedAsk}}};
}

Json A2AService::inbound_frames_json() const {
  std::lock_guard<std::mutex> lock(mutex_);
  Json::Object out;
  for (const auto& [k, v] : inboundFrames_) {
    out[k] = v;
  }
  return Json(out);
}

OriginAttribution A2AService::resolve_origin_attribution(const std::map<std::string, std::string>& headers) const {
  OriginAttribution attr;
  auto trim_copy = [](std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
  };
  auto is_uuid = [](const std::string& u) -> bool {
    if (u.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (u[i] != '-') return false;
      } else if (!std::isxdigit(static_cast<unsigned char>(u[i]))) {
        return false;
      }
    }
    return true;
  };

  auto verifiedOpt = header_ci(headers, "x-aauth-verified");
  if (!verifiedOpt || lower_ascii(trim_copy(*verifiedOpt)) != "true") {
    return attr;
  }
  if (auto subOpt = header_ci(headers, "x-aauth-agent-sub")) {
    attr.agentSub = trim_copy(*subOpt);
  }
  auto originOpt = header_ci(headers, "x-aauth-origin-instance");
  if (!originOpt) return attr;
  const std::string raw = trim_copy(*originOpt);
  if (raw.empty()) return attr;
  const std::string low = lower_ascii(raw);
  const std::string prefix = "urn:uuid:";
  if (low.size() != prefix.size() + 36 || low.rfind(prefix, 0) != 0) {
    attr.error = "invalid_origin_instance";
    return attr;
  }
  const std::string uuid = low.substr(prefix.size());
  if (!is_uuid(uuid)) {
    attr.error = "invalid_origin_instance";
    return attr;
  }
  std::string ownUuid = lower_ascii(trim_copy(instanceUuid_));
  if (ownUuid.rfind(prefix, 0) == 0) ownUuid = ownUuid.substr(prefix.size());
  if (uuid == ownUuid) {
    return attr;
  }
  attr.foreignOrigin = true;
  attr.originUuid = uuid;
  attr.originInstance = prefix + uuid;
  return attr;
}

std::pair<int, Json> A2AService::handle_rpc(const std::map<std::string, std::string>& headers,
                                            const Json& body,
                                            const DispatchStatusCallback& onDispatchStatus,
                                            const CommitIngressCallback& onCommitIngress,
                                            const AttributedCommitIngressCallback& onAttributedCommitIngress) {
  if (!body.is_object()) {
    return {400, jsonrpc_error(Json(nullptr), -32600, "Invalid JSON-RPC request object")};
  }
  const Json rpcId = body.object().count("id") ? body.at("id") : Json(nullptr);
  if (body.at("jsonrpc").as_string() != "2.0" || body.at("method").as_string().empty()) {
    return {400, jsonrpc_error(rpcId, -32600, "Invalid Request: expected jsonrpc '2.0' and method")};
  }

  if (auto ver = header_ci(headers, "a2a-version")) {
    if (*ver != "1.0" && *ver != kA2aVersion) {
      return {400, jsonrpc_error(rpcId, -32602, "Unsupported A2A-Version header")};
    }
  }
  if (auto exts = header_ci(headers, "a2a-extensions")) {
    if (exts->find(kExtensionUri) == std::string::npos) {
      return {400, jsonrpc_error(rpcId, -32602, "Missing required re-a2a-v0.1 URI in A2A-Extensions")};
    }
  } else {
    return {400, jsonrpc_error(rpcId, -32602, "Missing A2A-Extensions header")};
  }

  const std::string method = body.at("method").as_string();
  const Json& params = body.at("params");

  if (method == "tasks/get" || method == "GetTask") {
    const std::string taskId = params.at("id").as_string();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tasks_.find(taskId);
    if (it == tasks_.end()) {
      return {404, jsonrpc_error(rpcId, -32004, "Task not found")};
    }
    return {200, jsonrpc_ok(rpcId, Json::Object{{"task", it->second}})};
  }

  if (method == "tasks/cancel" || method == "CancelTask") {
    const std::string taskId = params.at("id").as_string();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tasks_.find(taskId);
    if (it == tasks_.end()) {
      return {404, jsonrpc_error(rpcId, -32004, "Task not found")};
    }
    it->second.object()["status"] = Json::Object{{"state", "TASK_STATE_CANCELED"}};
    return {200, jsonrpc_ok(rpcId, Json::Object{{"task", it->second}})};
  }

  if (method != "message/send" && method != "SendMessage") {
    return {404, jsonrpc_error(rpcId, -32601, "Method not found: " + method)};
  }

  if (!enabled_) {
    return {503, jsonrpc_error(rpcId, -32002, "A2A participation is not-active")};
  }

  const Json& msg = params.at("message");
  if (!msg.is_object()) {
    return {400, jsonrpc_error(rpcId, -32602, "params.message object is required")};
  }
  const Json& ext = msg.at("metadata").at(kExtensionUri);
  if (!ext.is_object()) {
    return {400, jsonrpc_error(rpcId, -32602, "message.metadata must include re-a2a-v0.1 extension object")};
  }
  if (contains_forbidden_token_key(ext)) {
    return {400, jsonrpc_error(rpcId, -32602, "token_in_extension_forbidden")};
  }
  if (const std::string frameErr = validate_frame_profile(ext); !frameErr.empty()) {
    return {400, jsonrpc_error(rpcId, -32602, frameErr)};
  }

  const OriginAttribution originAttr = resolve_origin_attribution(headers);
  if (!originAttr.error.empty()) {
    return {400, jsonrpc_error(rpcId, -32602, originAttr.error)};
  }

  const std::string sessionId = json_string_or_fallback(
    msg, "contextId",
    json_string_or_fallback(ext.at("context"), "contextId", "default"));
  const std::string auditSessionId = originAttr.foreignOrigin
    ? ("foreign:" + originAttr.originInstance + ":" + sessionId)
    : sessionId;
  const Json& extDispatch = ext.at("dispatch");
  const std::string dispatchId = json_string_or_fallback(extDispatch, "dispatchId", "");
  const std::string msgId = json_string_or_fallback(msg, "messageId", "");
  std::string preparer = json_string_or_fallback(extDispatch, "preparer", "");
  if (originAttr.foreignOrigin) {
    if (preparer.empty() || preparer == instanceUuid_) {
      preparer = originAttr.originInstance;
    }
  } else if (preparer.empty()) {
    preparer = json_string_or_fallback(extDispatch, "instanceUuid", instanceUuid_);
  }
  const std::string hook = json_string_or_fallback(ext, "hook", "steps/userMessage");

  std::optional<Json> commitValues;
  if (msg.at("parts").is_array()) {
    for (const auto& part : msg.at("parts").array()) {
      if (!part.is_object()) continue;
      const Json& d = part.at("data");
      if (d.is_object() && d.at("values").is_object()) {
        commitValues = d.at("values");
        break;
      }
    }
  }

  Json decision;
  Json auditEntry;
  Json commitDecision(nullptr);
  bool committed = false;
  std::string askId;
  std::string taskId;
  std::string disposition;
  std::string effDispatchId = dispatchId;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    const long long seq = ++sequenceCounter_;
    if (effDispatchId.empty()) effDispatchId = "dispatch-" + std::to_string(seq);
    const std::string reqId = msgId.empty() ? ("req-" + std::to_string(seq)) : msgId;
    const Json clock = Json::Object{
      {"instance", instanceUuid_},
      {"lamport", static_cast<double>(seq)},
      {"step", static_cast<double>(seq)},
    };
    Json callerObj = params.at("caller").is_object()
      ? params.at("caller")
      : Json(Json::Object{{"service", "a2a-caller"}});
    if (originAttr.foreignOrigin) {
      callerObj.object()["originInstance"] = originAttr.originInstance;
      callerObj.object()["foreignOrigin"] = true;
      if (!originAttr.agentSub.empty()) callerObj.object()["agentSub"] = originAttr.agentSub;
    }
    Json evalPayload = Json::Object{
      {"request", Json::Object{
        {"requestId", reqId},
        {"sessionId", sessionId},
        {"nonce", msg.at("nonce").is_string() ? msg.at("nonce") : Json(std::string(""))},
        {"timestampMs", msg.at("timestampMs").is_number() ? msg.at("timestampMs") : Json(static_cast<double>(unix_now_ms()))},
      }},
      {"caller", callerObj},
      {"extension", ext},
      {"message", msg},
    };
    EvalResult res = evaluate_policy(policy_, hook, evalPayload, &clock, &replayCache_, unix_now_ms());
    ++ingressTotal_;
    decision = res.decision;
    auditEntry = append_session_audit_locked(auditSessionId, hook, evalPayload, decision, clock);
    disposition = decision.at("disposition").as_string();
    record_disposition_metric_locked(disposition);

    if (disposition == "allow" && commitValues.has_value()) {
      const long long cSeq = ++sequenceCounter_;
      const Json cClock = Json::Object{
        {"instance", instanceUuid_},
        {"lamport", static_cast<double>(cSeq)},
        {"step", static_cast<double>(cSeq)},
      };
      Json commitPayload = Json::Object{
        {"request", Json::Object{
          {"requestId", reqId + ":commit"},
          {"sessionId", sessionId},
          {"nonce", msg.at("nonce").is_string() ? msg.at("nonce") : Json(std::string(""))},
          {"timestampMs", static_cast<double>(unix_now_ms())},
        }},
        {"caller", callerObj},
        {"extension", ext},
        {"values", *commitValues},
      };
      EvalResult cRes = evaluate_policy(policy_, "steps/memoryStore", commitPayload, &cClock, &replayCache_, unix_now_ms());
      commitDecision = cRes.decision;
      auditEntry = append_session_audit_locked(auditSessionId, "steps/memoryStore", commitPayload, commitDecision, cClock);
      const std::string cDisp = commitDecision.at("disposition").as_string();
      record_disposition_metric_locked(cDisp);
      if (cDisp == "allow") {
        committed = true;
        ++commitsAllowed_;
        ++ingressCommitted_;
      } else {
        ++commitsDenied_;
      }
    }

    if (disposition == "ask") {
      askId = "ask-" + std::to_string(seq);
      Json::Object askFields{
        {"askId", askId},
        {"dispatchId", effDispatchId},
        {"sessionId", sessionId},
        {"hook", hook},
        {"reason", decision.at("reason")},
        {"requestHash", auditEntry.at("requestHash")},
        {"policyDigest", decision.at("policyDigest")},
        {"preparer", preparer},
        {"status", "pending"},
      };
      if (originAttr.foreignOrigin) {
        askFields["originInstance"] = originAttr.originInstance;
        askFields["foreignOrigin"] = true;
      }
      asks_[askId] = Json(askFields);
      askOrder_.push_back(askId);
      while (askOrder_.size() > 256) {
        asks_.erase(askOrder_.front());
        askOrder_.erase(askOrder_.begin());
      }
    }

    taskId = "task-" + std::to_string(seq);
    const std::string taskState = (disposition == "ask")
      ? "TASK_STATE_INPUT_REQUIRED"
      : (disposition == "deny" ? "TASK_STATE_FAILED" : "TASK_STATE_COMPLETED");
    Json::Object taskFields{
      {"id", taskId},
      {"contextId", sessionId},
      {"status", Json::Object{{"state", taskState}}},
      {"artifacts", Json::Array{
        Json::Object{
          {"artifactId", "art-" + std::to_string(seq)},
          {"parts", Json::Array{
            Json::Object{{"data", Json::Object{
              {"accepted", disposition == "allow"},
              {"disposition", disposition},
              {"committed", committed},
            }}},
          }},
          {"metadata", Json::Object{{kExtensionUri, ext}}},
        },
      }},
    };
    if (originAttr.foreignOrigin) {
      taskFields["originInstance"] = originAttr.originInstance;
      taskFields["foreignOrigin"] = true;
    }
    tasks_[taskId] = Json(taskFields);
    taskOrder_.push_back(taskId);
    while (taskOrder_.size() > 256) {
      tasks_.erase(taskOrder_.front());
      taskOrder_.erase(taskOrder_.begin());
    }

    if (disposition != "deny" && ext.at("frame").is_object()) {
      const Json& frameObj = ext.at("frame");
      const std::string assetId = json_string_or_fallback(frameObj, "assetId", "");
      const std::string contId = frameObj.at("continuation").is_object()
        ? json_string_or_fallback(frameObj.at("continuation"), "continuationId", "")
        : "";
      const std::string frameKey = originAttr.foreignOrigin
        ? ("foreign:" + originAttr.originInstance + ":" + assetId + ":" + contId)
        : ("local:" + assetId + ":" + contId);
      Json::Object frameRec{
        {"ownerInstance", originAttr.foreignOrigin ? originAttr.originInstance : instanceUuid_},
        {"foreignOrigin", originAttr.foreignOrigin},
        {"taskId", taskId},
        {"dispatchId", effDispatchId},
        {"sessionId", sessionId},
        {"frame", frameObj},
      };
      if (originAttr.foreignOrigin) {
        frameRec["originInstance"] = originAttr.originInstance;
      }
      if (!inboundFrames_.count(frameKey)) inboundFrameOrder_.push_back(frameKey);
      inboundFrames_[frameKey] = Json(frameRec);
      while (inboundFrameOrder_.size() > 256) {
        inboundFrames_.erase(inboundFrameOrder_.front());
        inboundFrameOrder_.erase(inboundFrameOrder_.begin());
      }
    }
  }

  if (disposition == "deny") {
    return {403, jsonrpc_error(rpcId, -32001, "Policy denied request", Json::Object{
      {"decision", decision},
      {"audit", auditEntry},
    })};
  }

  if (disposition == "ask") {
    if (onDispatchStatus && !dispatchId.empty()) {
      onDispatchStatus(dispatchId, "parked");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Json::Object askRes{
      {"task", tasks_.at(taskId)},
      {"askId", askId},
      {"decision", decision},
      {"audit", auditEntry},
    };
    if (originAttr.foreignOrigin) {
      askRes["originInstance"] = originAttr.originInstance;
      askRes["foreignOrigin"] = true;
    }
    return {200, jsonrpc_ok(rpcId, Json(askRes))};
  }

  if (committed && commitValues.has_value()) {
    if (onCommitIngress) onCommitIngress(*commitValues, ext);
    if (onAttributedCommitIngress) onAttributedCommitIngress(*commitValues, ext, originAttr);
  }

  std::lock_guard<std::mutex> lock(mutex_);
  Json::Object okRes{
    {"task", tasks_.at(taskId)},
    {"decision", decision},
    {"audit", auditEntry},
    {"committed", committed},
  };
  if (!commitDecision.is_null()) okRes["commitDecision"] = commitDecision;
  if (originAttr.foreignOrigin) {
    okRes["originInstance"] = originAttr.originInstance;
    okRes["foreignOrigin"] = true;
  }
  return {200, jsonrpc_ok(rpcId, Json(okRes))};
}

// Every call counts once in dispatchesTotal and once in exactly one outcome,
// by the status it returns, early refusals included (SURFACE_SPEC "A2A
// Framework Surface", telemetry; RealityEngine_CI#1226).
Json A2AService::dispatch_a2a(const Json& request,
                              const OutboundTransport& transport,
                              const DispatchStatusCallback& onDispatchStatus) {
  Json out = dispatch_a2a_uncounted(request, transport, onDispatchStatus);
  const std::string st = out.at("status").as_string();
  std::lock_guard<std::mutex> lock(mutex_);
  ++dispatchesTotal_;
  if (st == "delivered") ++dispatchesDelivered_;
  else if (st == "parked" || st == "pending") ++dispatchesParked_;
  else ++dispatchesFailed_;
  return out;
}

Json A2AService::dispatch_a2a_uncounted(const Json& request,
                                        const OutboundTransport& transport,
                                        const DispatchStatusCallback& onDispatchStatus) {
  if (!request.is_object()) {
    return Json::Object{{"status", "failed"}, {"error", "dispatch request must be an object"}};
  }
  const std::string dispatchId = json_string_or_fallback(request, "dispatchId", "");
  if (dispatchId.empty()) {
    return Json::Object{{"status", "failed"}, {"error", "dispatchId is required"}};
  }
  const int attempt = request.at("attempt").is_number() ? static_cast<int>(request.at("attempt").as_number()) : 1;
  const std::string agentId = json_string_or_fallback(request, "agentId", "");
  std::string targetUrl = json_string_or_fallback(request, "targetUrl", "");
  if (targetUrl.empty() && !agentId.empty()) {
    if (auto agentEntry = resolve_agent(agentId)) {
      targetUrl = json_string_or_fallback(*agentEntry, "url", "");
    }
  }
  if (targetUrl.empty()) {
    if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
    return Json::Object{{"dispatchId", dispatchId}, {"status", "failed"}, {"error", "agent_directory_unresolved"}};
  }

  const std::string preparer = json_string_or_fallback(request, "preparer", instanceUuid_);
  const std::string skill = json_string_or_fallback(request, "skill", "respond");
  const std::string prompt = json_string_or_fallback(request, "prompt", "Execute RealityEngine step");
  const std::string contextId = json_string_or_fallback(
    request, "contextId", "re:" + instanceUuid_ + ":" + dispatchId);
  const std::string messageId = "re:" + instanceUuid_ + ":" + dispatchId + ":" + std::to_string(attempt);

  Json::Object extObj;
  if (request.at("extension").is_object()) {
    extObj = request.at("extension").object();
  }
  if (!extObj.count("profile")) {
    extObj["profile"] = Json::Array{std::string("dispatch")};
  }
  Json::Object dispObj = extObj.count("dispatch") && extObj["dispatch"].is_object()
    ? extObj["dispatch"].object()
    : Json::Object{};
  dispObj["instanceUuid"] = instanceUuid_;
  dispObj["dispatchId"] = dispatchId;
  dispObj["skill"] = skill;
  dispObj["preparer"] = preparer;
  if (request.at("requiresApproval").is_bool()) dispObj["requiresApproval"] = request.at("requiresApproval");
  extObj["dispatch"] = Json(dispObj);
  if (!extObj.count("context")) {
    extObj["context"] = Json::Object{{"scope", "dispatch"}, {"contextId", contextId}};
  }
  const Json extension(extObj);

  if (contains_forbidden_token_key(extension)) {
    if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
    return Json::Object{{"dispatchId", dispatchId}, {"status", "failed"}, {"error", "token_in_extension_forbidden"}};
  }

  // § 7.3 (RealityEngine_CI#1229): the five pre-send hooks in order, each
  // decided against the same payload with requestId <messageId>:<hook>.
  // allow goes on, modify carries its redaction forward, and deny, ask or
  // defer stops the dispatch at that hook; a hook not reached is not recorded.
  static const char* const kPreSendHooks[] = {
    "steps/sessionStart", "steps/agentTrigger", "steps/userMessage",
    "steps/turnStart", "steps/toolCallRequest",
  };
  Json preDecision;
  Json openEntry;
  std::string askId;
  std::string disp = "allow";
  std::string stopHook;
  std::string sendPrompt = prompt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Json payload = Json::Object{
      {"request", Json::Object{
        {"sessionId", dispatchId},
        {"nonce", ""},
        {"timestampMs", static_cast<double>(unix_now_ms())},
      }},
      {"caller", request.at("caller").is_object() ? request.at("caller")
                                                  : Json(Json::Object{{"service", "perception-engine"}})},
      {"target", Json::Object{{"agentId", agentId}, {"url", targetUrl}}},
      {"prompt", Json::Object{{"text", prompt}}},
      {"extension", extension},
    };
    for (const char* hookName : kPreSendHooks) {
      const std::string hook(hookName);
      const long long seq = ++sequenceCounter_;
      const Json clock = Json::Object{
        {"instance", instanceUuid_},
        {"lamport", static_cast<double>(seq)},
        {"step", static_cast<double>(seq)},
      };
      Json::Object hookPayload = payload.object();
      Json::Object req = hookPayload["request"].object();
      req["requestId"] = messageId + ":" + hook;
      hookPayload["request"] = Json(req);
      const Json evalPayload(hookPayload);
      EvalResult res = evaluate_policy(policy_, hook, evalPayload, &clock, nullptr, unix_now_ms());
      preDecision = res.decision;
      disp = preDecision.at("disposition").as_string();
      record_disposition_metric_locked(disp);
      openEntry = append_session_audit_locked(dispatchId, hook, evalPayload, preDecision, clock);
      if (disp == "modify") {
        payload = res.effectivePayload;
        if (payload.at("prompt").is_object() && payload.at("prompt").at("text").is_string()) {
          sendPrompt = payload.at("prompt").at("text").as_string();
        }
        continue;
      }
      if (disp == "deny" || disp == "ask" || disp == "defer") {
        stopHook = hook;
        break;
      }
    }

    if (disp == "ask") {
      askId = "ask-" + std::to_string(sequenceCounter_);
      Json askObj = Json::Object{
        {"askId", askId},
        {"dispatchId", dispatchId},
        {"sessionId", dispatchId},
        {"hook", stopHook},
        {"reason", preDecision.at("reason")},
        {"requestHash", openEntry.at("requestHash")},
        {"policyDigest", preDecision.at("policyDigest")},
        {"preparer", preparer},
        {"status", "pending"},
      };
      asks_[askId] = askObj;
      askOrder_.push_back(askId);
    }
  }

  if (disp == "deny") {
    if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
    return Json::Object{
      {"dispatchId", dispatchId},
      {"status", "failed"},
      {"error", "acs:deny:" + stopHook + ":" + preDecision.at("reason").as_string()},
      {"chainHash", openEntry.at("chainHash")},
      {"decision", preDecision},
    };
  }
  if (disp == "ask" || disp == "defer") {
    if (onDispatchStatus) onDispatchStatus(dispatchId, "parked");
    Json::Object parked{
      {"dispatchId", dispatchId},
      {"status", "parked"},
      {"chainHash", openEntry.at("chainHash")},
      {"decision", preDecision},
    };
    if (disp == "ask") parked["askId"] = askId;
    return Json(parked);
  }

  const Json rpcReq = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", messageId},
    {"method", "SendMessage"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", messageId},
        {"role", "ROLE_USER"},
        {"contextId", contextId},
        {"parts", Json::Array{Json::Object{{"text", sendPrompt}}}},
        {"metadata", Json::Object{{kExtensionUri, extension}}},
      }},
      {"configuration", Json::Object{}},
    }},
  };
  const std::map<std::string, std::string> reqHeaders{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"Content-Type", "application/json"},
  };

  int httpStatus = 0;
  Json rpcResp(nullptr);
  if (transport) {
    auto [st, body] = transport(targetUrl, reqHeaders, rpcReq);
    httpStatus = st;
    rpcResp = body;
  } else {
    const char* reTls = std::getenv("RE_TLS");
    const std::string tlsEnv = reTls ? lower_ascii(reTls) : "";
    if (tlsEnv == "on" || tlsEnv == "true" || tlsEnv == "1") {
      if (targetUrl.rfind("https://", 0) != 0) {
        if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
        return Json::Object{
          {"dispatchId", dispatchId},
          {"status", "failed"},
          {"error", "tls_profile_violation: RE_TLS=on refuses plaintext target URL"},
          {"chainHash", openEntry.at("chainHash")},
        };
      }
      const auto tls = http::tls_settings_from_env();
      if (!tls.lane() || !tls.serving()) {
        if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
        return Json::Object{
          {"dispatchId", dispatchId},
          {"status", "failed"},
          {"error", "tls_profile_violation: RE_TLS=on requires RE_TLS_CA, RE_TLS_CERT, and RE_TLS_KEY"},
          {"chainHash", openEntry.at("chainHash")},
        };
      }
    }
    const std::string rpcUrl =
      (!targetUrl.empty() && targetUrl.back() == '/') ? (targetUrl + "a2a") : (targetUrl + "/a2a");
    try {
      const std::string rawResp = http::request_json("POST", rpcUrl, json::stringify(rpcReq), reqHeaders);
      httpStatus = 200;
      rpcResp = json::parse(rawResp);
    } catch (const std::exception& e) {
      if (onDispatchStatus) onDispatchStatus(dispatchId, "failed");
      return Json::Object{
        {"dispatchId", dispatchId},
        {"status", "failed"},
        {"error", std::string("a2a:transport:") + e.what()},
        {"chainHash", openEntry.at("chainHash")},
      };
    }
  }

  std::string ledgerStatus = "failed";
  std::string taskId;
  std::string outContextId = contextId;
  std::string errMsg;
  Json taskObj(nullptr);
  if (rpcResp.is_object() && rpcResp.at("result").is_object() && rpcResp.at("result").at("task").is_object()) {
    taskObj = rpcResp.at("result").at("task");
    taskId = json_string_or_fallback(taskObj, "id", "");
    outContextId = json_string_or_fallback(taskObj, "contextId", contextId);
    const std::string st = json_string_or_fallback(taskObj.at("status"), "state", "");
    if (st == "TASK_STATE_COMPLETED" || st == "completed") {
      ledgerStatus = "delivered";
    } else if (st == "TASK_STATE_INPUT_REQUIRED" || st == "input-required") {
      ledgerStatus = "parked";
    } else if (st == "TASK_STATE_CANCELED" || st == "canceled") {
      ledgerStatus = "failed";
      errMsg = "a2a:canceled";
    } else if (st == "TASK_STATE_REJECTED" || st == "rejected") {
      ledgerStatus = "failed";
      errMsg = "a2a:rejected";
    } else {
      ledgerStatus = "failed";
      errMsg = "a2a:failed:" + st;
    }
  } else {
    errMsg = rpcResp.is_object() && rpcResp.at("error").is_object()
      ? ("a2a:rpc:" + json_string_or_fallback(rpcResp.at("error"), "message", "error"))
      : ("a2a:http:" + std::to_string(httpStatus));
  }

  Json sealEntry;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const long long resSeq = ++sequenceCounter_;
    const Json rClock = Json::Object{
      {"instance", instanceUuid_},
      {"lamport", static_cast<double>(resSeq)},
      {"step", static_cast<double>(resSeq)},
    };
    const Json rPayload = Json::Object{
      {"request", Json::Object{
        {"requestId", messageId + ":result"},
        {"sessionId", dispatchId},
        {"nonce", ""},
        {"timestampMs", static_cast<double>(unix_now_ms())},
      }},
      {"ledgerStatus", ledgerStatus},
    };
    const EvalResult rRes = evaluate_policy(policy_, "steps/toolCallResult", rPayload, &rClock, nullptr, unix_now_ms());
    record_disposition_metric_locked(rRes.decision.at("disposition").as_string());
    sealEntry = append_session_audit_locked(dispatchId, "steps/toolCallResult", rPayload, rRes.decision, rClock);
    if (rRes.decision.at("disposition").as_string() != "allow") {
      ledgerStatus = "failed";
      errMsg = "acs:deny:steps/toolCallResult";
    }
  }

  if (onDispatchStatus) onDispatchStatus(dispatchId, ledgerStatus);
  Json::Object out{
    {"dispatchId", dispatchId},
    {"status", ledgerStatus},
    {"messageId", messageId},
    {"contextId", outContextId},
    {"taskId", taskId},
    {"chainHash", sealEntry.at("chainHash")},
    {"providerReceipt", Json::Object{
      {"externalRunId", taskId},
      {"contextId", outContextId},
      {"agentUrl", targetUrl},
      {"chainHash", sealEntry.at("chainHash")},
    }},
  };
  if (!errMsg.empty()) out["error"] = errMsg;
  if (!taskObj.is_null()) out["task"] = taskObj;
  return Json(out);
}

Json A2AService::wrap_mcp_call(const std::string& sessionId,
                               const std::string& mcpMethod,
                               const Json& params,
                               const McpExecutor& executor) {
  const std::string hook = (mcpMethod == "tools/call")
    ? std::string("steps/toolCallRequest")
    : ("protocols/MCP/" + mcpMethod);
  Json decision;
  Json auditEntry;
  std::string disp;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++mcpCallsTotal_;
    const long long seq = ++sequenceCounter_;
    const std::string reqId = "mcp-" + std::to_string(seq);
    const Json clock = Json::Object{
      {"instance", instanceUuid_},
      {"lamport", static_cast<double>(seq)},
      {"step", static_cast<double>(seq)},
    };
    const Json payload = Json::Object{
      {"request", Json::Object{
        {"requestId", reqId},
        {"sessionId", sessionId},
        {"nonce", ""},
        {"timestampMs", static_cast<double>(unix_now_ms())},
      }},
      {"method", mcpMethod},
      {"params", params},
    };
    EvalResult res = evaluate_policy(policy_, hook, payload, &clock, nullptr, unix_now_ms());
    decision = res.decision;
    disp = decision.at("disposition").as_string();
    record_disposition_metric_locked(disp);
    auditEntry = append_session_audit_locked(sessionId, hook, payload, decision, clock);
  }
  if (disp != "allow") {
    return Json::Object{
      {"allowed", false},
      {"hook", hook},
      {"decision", decision},
      {"audit", auditEntry},
    };
  }
  Json execResult(Json::Object{{"ok", true}});
  if (executor) {
    execResult = executor(mcpMethod, params);
  }
  if (mcpMethod == "tools/call") {
    std::lock_guard<std::mutex> lock(mutex_);
    const long long rSeq = ++sequenceCounter_;
    const Json rClock = Json::Object{
      {"instance", instanceUuid_},
      {"lamport", static_cast<double>(rSeq)},
      {"step", static_cast<double>(rSeq)},
    };
    const Json rPayload = Json::Object{
      {"request", Json::Object{
        {"requestId", "mcp-res-" + std::to_string(rSeq)},
        {"sessionId", sessionId},
        {"nonce", ""},
        {"timestampMs", static_cast<double>(unix_now_ms())},
      }},
      {"method", mcpMethod},
    };
    const EvalResult rRes = evaluate_policy(policy_, "steps/toolCallResult", rPayload, &rClock, nullptr, unix_now_ms());
    auditEntry = append_session_audit_locked(sessionId, "steps/toolCallResult", rPayload, rRes.decision, rClock);
  }
  return Json::Object{
    {"allowed", true},
    {"hook", hook},
    {"decision", decision},
    {"audit", auditEntry},
    {"result", execResult},
  };
}

} // namespace reality::a2a
