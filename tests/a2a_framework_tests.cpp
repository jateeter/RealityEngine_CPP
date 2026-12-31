#include "reality/a2a_framework.hpp"
#include "reality/reality.hpp"
#include "reality/kline.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace reality;
using namespace reality::a2a;

static int failures = 0;
#define CHECK(cond, what)                                                   \
  do {                                                                      \
    if (cond) std::cout << "  PASS: " << what << "\n";                     \
    else { std::cout << "  FAIL: " << what << "  (" #cond ")\n"; ++failures; } \
  } while (0)

namespace {

void test_jcs_and_audit_verdict() {
  std::cout << "[suite] JCS canonical, HKDF/HMAC audit chain, and CI#929 verdict signing\n";

  const Json jcsInput = json::parse(R"({
    "z": 1.0,
    "a": "café",
    "b": -0.0,
    "nested": { "k2": [true, false, null], "k1": 42 }
  })");
  CHECK(kline::jcs(jcsInput) ==
          R"({"a":"café","b":0,"nested":{"k1":42,"k2":[true,false,null]},"z":1})",
        "V-C1 JCS UTF-16 & ECMAScript numeric formatting");
  CHECK(sha256_jcs(jcsInput) ==
          "3e6913e93d2d99c64a89dac3380ae67e749407faeabdb3d2baedde717fc19b4c",
        "V-C2 JCS SHA-256 matches frozen oracle");

  const std::vector<uint8_t> masterKey = sha256_raw("re-a2a-v0.1-fixture-master");
  const std::vector<uint8_t> instanceKey = sha256_raw("re-a2a-v0.1-fixture-instance");
  const std::vector<uint8_t> sessionKey = derive_session_key(masterKey, "disp-42");

  const Json stepsJson = json::parse(R"([
    {
      "hook": "steps/sessionStart",
      "disposition": "allow",
      "reason": "session-open",
      "policyDigest": "cb61a963c6ded526ee784279f6f574760425049326c8a5331d8e4cada93861f3",
      "klineRef": "kline-ifrs-99",
      "clock": { "instance": "inst-cpp-1-0001", "lamport": 100, "step": 1 },
      "requestPayload": { "sessionId": "disp-42", "step": 1 },
      "entry": { "event": "sessionStart" }
    },
    {
      "hook": "steps/sessionEnd",
      "disposition": "allow",
      "reason": "session-seal",
      "policyDigest": "cb61a963c6ded526ee784279f6f574760425049326c8a5331d8e4cada93861f3",
      "klineRef": "kline-ifrs-99",
      "clock": { "instance": "inst-cpp-1-0001", "lamport": 105, "step": 2 },
      "requestPayload": { "sessionId": "disp-42", "step": 2 },
      "entry": { "event": "sessionEnd" }
    }
  ])");

  const Json chain = build_audit_chain(stepsJson.array(), &sessionKey);
  CHECK(chain.is_array() && chain.array().size() == 2, "Audit chain has 2 entries");
  CHECK(chain.array()[0].at("chainHash").as_string() ==
          "a1b1d844757e959b534cb1efd97c1dd4544ad551bf91b17b31ca1608cc65513c",
        "V-A1 seq=0 chainHash matches golden fixture");
  CHECK(chain.array()[0].at("signature").as_string() ==
          "ad12c69b15e410c3ad51921c61d91c9994fddd5c3884a68bdcc0170dddfc74b4",
        "V-A1 seq=0 HKDF HMAC signature matches golden fixture");
  CHECK(chain.array()[1].at("chainHash").as_string() ==
          "b49bf9e3393a17b62849d78198f62d1aa1cb7c4e43fbdc6b7d6f48ab1a696c17",
        "V-A1 seq=1 chainHash matches golden fixture");
  CHECK(chain.array()[1].at("signature").as_string() ==
          "ed40a9cfe63762a0181afd5e497d19cafaab542be4827383f806d7c2299247d4",
        "V-A1 seq=1 HKDF HMAC signature matches golden fixture");
  CHECK(verify_audit_chain(chain.array(), &sessionKey).empty(), "verify_audit_chain accepts valid chain");

  Json::Array tampered = chain.array();
  tampered[0].object()["signature"] = std::string(64, 'f');
  CHECK(!verify_audit_chain(tampered, &sessionKey).empty(), "V-A2 tampered audit signature rejected");

  const Json verdictInput = json::parse(R"({
    "voteId": "vote-77",
    "instanceUuid": "inst-cpp-1-0001",
    "corpusDigest": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
    "contextDigest": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
    "verdict": "allow"
  })");
  Json::Object voteWithChain = verdictInput.object();
  voteWithChain["chainHash"] = chain.array()[1].at("chainHash");
  const std::string sig = sign_instance_verdict(instanceKey, Json(voteWithChain));
  CHECK(sig == "2c6818d8dd9bb442fdcc2b9dd1a93ffece8209e4bdf8b89c6e6dd1476d531479",
        "V-A4 CI#929 verdict signature matches golden fixture");
  CHECK(verify_instance_verdict(instanceKey, Json(voteWithChain), sig),
        "verify_instance_verdict accepts genuine signature");
  CHECK(!verify_instance_verdict(instanceKey, Json(voteWithChain), std::string(64, '0')),
        "V-A2 bogus verdict signature rejected");
}

void test_policy_evaluation() {
  std::cout << "[suite] K7 Governance policy evaluator (golden + negative cases)\n";

  const Json clock = json::parse(R"({"instance":"inst-cpp-1-0001","lamport":200,"step":3})");
  const Json pol = json::parse(R"({
    "policyVersion": "re-a2a-policy-v0.1",
    "default": { "disposition": "deny", "reason": "no-rule" },
    "rules": [
      {
        "id": "allow-reply-from-langstack",
        "hook": "steps/userMessage",
        "when": {
          "all": [
            { "field": "caller.service", "op": "eq", "value": "localLangChainStack" },
            { "field": "extension.dispatch.skill", "op": "in", "value": ["re.reply"] }
          ]
        },
        "then": { "disposition": "allow", "reason": "langstack-reply" }
      },
      {
        "id": "ask-high-risk-trigger",
        "hook": "steps/agentTrigger",
        "when": { "field": "target.tier", "op": "eq", "value": "privileged" },
        "then": { "disposition": "ask", "reason": "requires-distinct-approver" }
      },
      {
        "id": "allow-commit",
        "hook": "steps/memoryStore",
        "when": { "field": "caller.service", "op": "eq", "value": "localLangChainStack" },
        "then": { "disposition": "allow", "reason": "commit-ok" }
      }
    ]
  })");
  CHECK(validate_policy(pol).empty(), "V-G2 policy validates cleanly");
  CHECK(policy_digest(pol) ==
          "cb61a963c6ded526ee784279f6f574760425049326c8a5331d8e4cada93861f3",
        "V-G2 policyDigest matches frozen fixture");

  auto c1 = evaluate_policy(pol, "steps/userMessage", json::parse(R"({
    "request": {"requestId": "req-1", "sessionId": "disp-42"},
    "caller": {"service": "localLangChainStack"},
    "extension": {"dispatch": {"skill": "re.reply"}}
  })"), &clock);
  CHECK(c1.decision.at("disposition").as_string() == "allow" &&
          c1.decision.at("reason").as_string() == "langstack-reply",
        "V-G2 case 1 allow");

  auto c2 = evaluate_policy(pol, "steps/agentTrigger", json::parse(R"({
    "request": {"requestId": "req-2", "sessionId": "disp-42"},
    "target": {"tier": "privileged"}
  })"), &clock);
  CHECK(c2.decision.at("disposition").as_string() == "ask" &&
          c2.decision.at("reason").as_string() == "requires-distinct-approver",
        "V-G2 case 2 ask");

  auto c3 = evaluate_policy(pol, "steps/userMessage", json::parse(R"({
    "request": {"requestId": "req-3", "sessionId": "disp-42"},
    "caller": {"service": "unknownExternal"},
    "extension": {"dispatch": {"skill": "re.reply"}}
  })"), &clock);
  CHECK(c3.decision.at("disposition").as_string() == "deny" &&
          c3.decision.at("reason").as_string() == "no-rule",
        "V-G2 case 3 default deny");

  auto c4 = evaluate_policy(pol, "steps/memoryStore", json::parse(R"({
    "request": {"requestId": "req-4", "sessionId": "disp-42"},
    "caller": {"service": "localLangChainStack"},
    "sourceMappingId": "acp-openclaw-completion",
    "values": {"risk": 0.75}
  })"), &clock);
  CHECK(c4.decision.at("disposition").as_string() == "allow" &&
          c4.effectivePayload.at("values").at("risk").as_number() == 0.75,
        "V-G2 case 4 values intact");

  // Negative V-G1: missing policy fails closed
  auto failClosed = evaluate_policy(std::nullopt, "steps/userMessage", json::parse("{}"));
  CHECK(failClosed.decision.at("disposition").as_string() == "deny" &&
          failClosed.decision.at("reason").as_string() == "missing_policy_fail_closed",
        "V-G1 missing policy fails closed");

  // Negative V-G3: modify on memoryStore / immutable fields
  const Json badMod = json::parse(R"({
    "policyVersion": "re-a2a-policy-v0.1",
    "default": { "disposition": "deny", "reason": "no-rule" },
    "rules": [
      {
        "id": "bad-modify-commit",
        "hook": "steps/memoryStore",
        "when": { "field": "caller.service", "op": "eq", "value": "localLangChainStack" },
        "then": { "disposition": "modify", "redact": ["prompt.text"] }
      },
      {
        "id": "bad-modify-immutable-field",
        "hook": "steps/userMessage",
        "when": { "field": "caller.service", "op": "eq", "value": "localLangChainStack" },
        "then": { "disposition": "modify", "redact": ["values.risk"] }
      }
    ]
  })");
  CHECK(!validate_policy(badMod, false).empty(), "V-G3 validate_policy rejects immutable modify");
  auto m1 = evaluate_policy(badMod, "steps/memoryStore", json::parse(R"({
    "request": {"requestId": "req-m-1", "sessionId": "sess-2"},
    "caller": {"service": "localLangChainStack"},
    "values": {"risk": 0.9}
  })"));
  CHECK(m1.decision.at("disposition").as_string() == "deny" &&
          m1.decision.at("reason").as_string() == "modify_unsupported",
        "V-G3 commit gate modify -> modify_unsupported");

  auto m2 = evaluate_policy(badMod, "steps/userMessage", json::parse(R"({
    "request": {"requestId": "req-m-2", "sessionId": "sess-2"},
    "caller": {"service": "localLangChainStack"},
    "values": {"risk": 0.9}
  })"));
  CHECK(m2.decision.at("disposition").as_string() == "deny" &&
          m2.decision.at("reason").as_string() == "modify_immutable_field_refused",
        "V-G3 modify immutable field refused");

  // Negative V-G4: forbidden SLA field
  const Json badSla = json::parse(R"({
    "policyVersion": "re-a2a-policy-v0.1",
    "default": {"disposition": "deny"},
    "rules": [{"id": "illegal", "hook": "steps/agentTrigger",
               "when": {"field": "slaSeconds", "op": "eq", "value": 60},
               "then": {"disposition": "allow"}}]
  })");
  CHECK(!validate_policy(badSla).empty(), "V-G4 forbidden slaSeconds rejected");

  // Negative V-G5: replay and clock skew
  ReplayCache rc;
  const long long nowMs = 1765056000000LL;
  const Json replayPol = json::parse(R"({
    "policyVersion": "re-a2a-policy-v0.1",
    "default": {"disposition": "deny", "reason": "no-rule"},
    "rules": [{"id": "ok", "hook": "steps/userMessage",
               "when": {"field": "caller.service", "op": "eq", "value": "localLangChainStack"},
               "then": {"disposition": "allow", "reason": "ok"}}]
  })");
  const Json p1 = json::parse(R"({
    "request": {"requestId": "req-r-1", "sessionId": "sess-r", "nonce": "n-1", "timestampMs": 1765056000000},
    "caller": {"service": "localLangChainStack"}
  })");
  const Json pSkew = json::parse(R"({
    "request": {"requestId": "req-r-2", "sessionId": "sess-r", "nonce": "n-2", "timestampMs": 1765055000000},
    "caller": {"service": "localLangChainStack"}
  })");
  CHECK(evaluate_policy(replayPol, "steps/userMessage", p1, nullptr, &rc, nowMs).decision.at("disposition").as_string() == "allow",
        "V-G5 initial request allowed");
  CHECK(evaluate_policy(replayPol, "steps/userMessage", p1, nullptr, &rc, nowMs).decision.at("reason").as_string() == "replay_detected",
        "V-G5 replayed request denied");
  CHECK(evaluate_policy(replayPol, "steps/userMessage", pSkew, nullptr, &rc, nowMs).decision.at("reason").as_string() == "clock_skew",
        "V-G5 skewed timestamp denied");
}

void test_k2_service_routes_and_asks() {
  std::cout << "[suite] K2 Agent Card, JSON-RPC /a2a, asks lifecycle, distinct approver guard\n";

  A2AService svc("inst-pe-test-0001", 5300);
  const Json card = svc.agent_card("");
  CHECK(card.at("version").as_string() == "1.0.1", "Agent Card declares A2A 1.0.1");
  CHECK(card.at("capabilities").at("extensions").array()[0].at("uri").as_string() == kExtensionUri &&
          card.at("capabilities").at("extensions").array()[0].at("required").as_bool(),
        "Agent Card requires re-a2a-v0.1 extension URI");

  const Json status = svc.status_json();
  CHECK(status.at("reA2aVersion").as_string() == "re-a2a-v0.1" &&
          status.at("acsVersion").as_string() == "0.1.5" &&
          status.at("enabled").as_bool(),
        "Status endpoint matches K2 schema fields");

  const std::map<std::string, std::string> headers{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
  };

  // Token leak rejection (V-X2)
  const Json tokenLeakRpc = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "rpc-leak"},
    {"method", "message/send"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-leak"},
        {"contextId", "sess-leak"},
        {"metadata", Json::Object{
          {kExtensionUri, Json::Object{{"dispatch", Json::Object{{"dispatchId", "d-1"}}}, {"bearerToken", "secret"}}},
        }},
      }},
    }},
  };
  auto [leakSt, leakBody] = svc.handle_rpc(headers, tokenLeakRpc);
  CHECK(leakSt == 400 && leakBody.at("error").is_object(), "Token leak in extension rejected 400");

  // Extended AAUTH-17 V-X2 credential leak checks (keys, private JWK d, JWT/Bearer/sig=jwt; strings)
  const std::vector<std::pair<std::string, Json>> vx2Cases{
    {"legacy token in capabilityScope", Json::Object{{"frame", Json::Object{{"capabilityScope", Json::Object{{"token", "secret-bearer-leak"}}}}}}},
    {"legacy accessToken", Json::Object{{"frame", Json::Object{{"accessToken", "opaque-access-leak"}}}}},
    {"signature-key header", Json::Object{{"frame", Json::Object{{"signature-key", "sig=jwt; jwt=\"eyJhbGciOiJFZDI1NTE5In0.eyJzdWIiOiJhIn0.c2ln\""}}}}},
    {"aauthAccess key", Json::Object{{"frame", Json::Object{{"capabilityScope", Json::Object{{"aauthAccess", "eyJhbGciOiJFZDI1NTE5In0.eyJzdWIiOiJhIn0.c2ln"}}}}}}},
    {"signature-input key", Json::Object{{"dispatch", Json::Object{{"signature-input", "sig=(\"@method\")"}}}}},
    {"private_key key", Json::Object{{"dispatch", Json::Object{{"private_key", "raw-key"}}}}},
    {"private JWK kty+d", Json::Object{{"dispatch", Json::Object{{"jwk", Json::Object{{"kty", "OKP"}, {"crv", "Ed25519"}, {"x", "pub"}, {"d", "priv"}}}}}}},
    {"Authorization header", Json::Object{{"headers", Json::Object{{"Authorization", "Bearer leaked-header"}}}}},
    {"compact JWT in innocent string", Json::Object{{"dispatch", Json::Object{{"note", "prefix eyJhbGciOiJFZDI1NTE5In0.eyJzdWIiOiJhIn0.c2ln suffix"}}}}},
    {"Bearer string in innocent field", Json::Object{{"dispatch", Json::Object{{"note", "Bearer leaked-value"}}}}},
    {"sig=jwt; in innocent field", Json::Object{{"dispatch", Json::Object{{"note", "sig=jwt; jwt=\"abc\""}}}}},
    {"ASCII uppercase TOKEN", Json::Object{{"dispatch", Json::Object{{"TOKEN", "secret"}}}}},
    {"ASCII uppercase SIG=JWT;", Json::Object{{"dispatch", Json::Object{{"note", "SIG=JWT; jwt=\"abc\""}}}}},
  };
  for (const auto& [label, extPayload] : vx2Cases) {
    const Json rpc = Json::Object{
      {"jsonrpc", "2.0"},
      {"id", "rpc-vx2"},
      {"method", "message/send"},
      {"params", Json::Object{
        {"message", Json::Object{
          {"messageId", "m-vx2"},
          {"contextId", "sess-vx2"},
          {"metadata", Json::Object{{kExtensionUri, extPayload}}},
        }},
      }},
    };
    auto [st, b] = svc.handle_rpc(headers, rpc);
    CHECK(st == 400 && b.at("error").is_object() &&
          b.at("error").at("message").as_string() == "token_in_extension_forbidden",
          ("V-X2 rejected 400 token_in_extension_forbidden: " + label).c_str());
  }
  // CI#1270: ASCII-only case folding — non-ASCII Kelvin sign (U+212A = E2 84 AA)
  // and Turkish dotted-I (U+0130 = C4 B0) must NOT fold into forbidden ASCII keys/snippets.
  const std::vector<std::pair<std::string, Json>> allowedNonAscii{
    {"Kelvin sign toKen", Json::Object{{"dispatch", Json::Object{{"dispatchId", "d-vx2-u1"}, {"to\xE2\x84\xAA" "en", "not-a-credential"}}}}},
    {"Kelvin sign Kty+d", Json::Object{{"dispatch", Json::Object{{"dispatchId", "d-vx2-u2"}, {"jwk", Json::Object{{"\xE2\x84\xAA" "ty", "OKP"}, {"d", "not-a-jwk"}}}}}}},
    {"Turkish dotted-I key and string", Json::Object{{"dispatch", Json::Object{{"dispatchId", "d-vx2-u3"}, {"author\xC4\xB0" "zation", "s\xC4\xB0" "g=jwt; note"}}}}},
  };
  int nonAsciiIdx = 0;
  for (const auto& [label, extPayload] : allowedNonAscii) {
    ++nonAsciiIdx;
    const Json rpc = Json::Object{
      {"jsonrpc", "2.0"},
      {"id", "rpc-vx2-u-" + std::to_string(nonAsciiIdx)},
      {"method", "message/send"},
      {"params", Json::Object{
        {"message", Json::Object{
          {"messageId", "m-vx2-u-" + std::to_string(nonAsciiIdx)},
          {"contextId", "sess-vx2-u-" + std::to_string(nonAsciiIdx)},
          {"metadata", Json::Object{{kExtensionUri, extPayload}}},
        }},
      }},
    };
    auto [st, b] = svc.handle_rpc(headers, rpc);
    CHECK(st == 200 && b.at("result").is_object(),
          ("V-X2 ASCII-only folding allows " + label).c_str());
  }
  // Public JWK (kty without d) and clean capabilityScope must pass
  const Json cleanRpc = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "rpc-vx2-clean"},
    {"method", "message/send"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-vx2-clean"},
        {"contextId", "sess-vx2-clean"},
        {"metadata", Json::Object{{kExtensionUri, Json::Object{
          {"profile", Json::Array{"dispatch", "frame"}},
          {"dispatch", Json::Object{{"dispatchId", "d-clean"}, {"jwk", Json::Object{{"kty", "OKP"}, {"crv", "Ed25519"}, {"x", "example-public-x"}}}}},
          {"frame", Json::Object{{"assetId", "asset-1"}, {"continuation", Json::Object{{"continuationId", "k-1"}, {"generation", 1.0}}}, {"echo", Json::Object{{"tag", "e1"}}}, {"capabilityScope", Json::Object{{"frameId", "asset-1"}, {"scopes", Json::Array{"pod:read"}}}}}},
        }}}},
      }},
    }},
  };
  auto [cleanSt, cleanBody] = svc.handle_rpc(headers, cleanRpc);
  CHECK(cleanSt == 200 && cleanBody.at("result").is_object(), "Clean extension with public JWK (no d) passes V-X2");

  // Allow roundtrip
  const Json extAllow = Json::Object{
    {"dispatch", Json::Object{{"dispatchId", "disp-allow-1"}, {"instanceUuid", "inst-pe-test-0001"}}},
    {"context", Json::Object{{"scope", "frame"}, {"contextId", "sess-1"}}},
    {"frame", Json::Object{{"generation", 1}, {"echo", Json::Object{{"tag", "e1"}}}}},
  };
  const Json allowRpc = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "rpc-1"},
    {"method", "message/send"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-allow-1"},
        {"contextId", "sess-1"},
        {"metadata", Json::Object{{kExtensionUri, extAllow}}},
      }},
    }},
  };
  auto [allowSt, allowBody] = svc.handle_rpc(headers, allowRpc);
  CHECK(allowSt == 200 &&
          allowBody.at("result").at("task").at("status").at("state").as_string() == "TASK_STATE_COMPLETED",
        "POST /a2a allow returns TASK_STATE_COMPLETED");

  // Ask -> parked -> distinct approver guard -> unparked
  std::vector<std::pair<std::string, std::string>> dispatchEvents;
  auto cb = [&](const std::string& dId, const std::string& st) {
    dispatchEvents.emplace_back(dId, st);
  };
  const Json askRpc = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "rpc-ask"},
    {"method", "message/send"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-ask-1"},
        {"contextId", "sess-ask"},
        {"metadata", Json::Object{
          {kExtensionUri, Json::Object{
            {"dispatch", Json::Object{
              {"dispatchId", "disp-ask-1"},
              {"instanceUuid", "inst-pe-test-0001"},
              {"preparer", "agent-preparer"},
              {"requiresApproval", true},
            }},
            {"context", Json::Object{{"scope", "frame"}, {"contextId", "sess-ask"}}},
          }},
        }},
      }},
    }},
  };
  auto [askSt, askBody] = svc.handle_rpc(headers, askRpc, cb);
  const std::string askId = askBody.at("result").at("askId").as_string();
  CHECK(askSt == 200 && !askId.empty() &&
          askBody.at("result").at("task").at("status").at("state").as_string() == "TASK_STATE_INPUT_REQUIRED",
        "Ask disposition parks task with INPUT_REQUIRED");
  CHECK(dispatchEvents.size() == 1 && dispatchEvents[0] == std::make_pair(std::string("disp-ask-1"), std::string("parked")),
        "Ask transitions dispatch record to parked");

  auto [selfSt, _selfBody] = svc.resolve_ask(askId, Json::Object{
    {"decision", "approve"}, {"approver", "agent-preparer"}
  }, cb);
  CHECK(selfSt == 403, "Self-approval (approver == preparer) returns 403");

  auto [okSt, okBody] = svc.resolve_ask(askId, Json::Object{
    {"decision", "approve"}, {"approver", "reviewer-distinct"}, {"reason", "verified"}
  }, cb);
  CHECK(okSt == 200 && okBody.at("ask").at("status").as_string() == "approved",
        "Distinct approver approves pending ask");
  CHECK(dispatchEvents.size() == 2 && dispatchEvents[1] == std::make_pair(std::string("disp-ask-1"), std::string("unparked")),
        "Approval transitions dispatch record to unparked");

  auto [dupSt, _dupBody] = svc.resolve_ask(askId, Json::Object{
    {"decision", "deny"}, {"approver", "reviewer-distinct"}
  }, cb);
  CHECK(dupSt == 409, "Re-resolving already approved ask returns 409");
}

void test_k4_k6_k9_k10_k11_remainder() {
  std::cout << "[suite] K4 dispatch, K5 commit gate, K6 directory, K9 telemetry/AgBOM, K10 MCP, K11 mTLS gate\n";

  namespace fs = std::filesystem;
  const fs::path tmpDir = fs::temp_directory_path() / "cpp_a2a_k6_test.json";
  {
    std::ofstream out(tmpDir);
    out << R"({
      "a2a": {
        "agents": {
          "localLangChainStack": {
            "url": "https://127.0.0.1:8090",
            "skills": ["ifrs-steward"],
            "mtls": true
          }
        }
      }
    })";
  }

  A2AService svc("inst-pe-test-0002", 5300);
  svc.load_directory(tmpDir.string());
  fs::remove(tmpDir);

  auto resolved = svc.resolve_agent("localLangChainStack");
  CHECK(resolved.has_value() && resolved->at("url").as_string() == "https://127.0.0.1:8090",
        "K6 resolve_agent reads a2a.agents from integrations.json");
  CHECK(!svc.resolve_agent("nonexistent-agent").has_value(), "K6 unknown agent returns nullopt");

  // K4 outbound dispatch: completed -> delivered
  std::vector<std::pair<std::string, std::string>> ledgerEvents;
  std::string capturedUrl;
  std::string capturedMsgId;
  auto transportOk = [&](const std::string& url,
                         const std::map<std::string, std::string>& hdrs,
                         const Json& rpc) -> std::pair<int, Json> {
    capturedUrl = url;
    capturedMsgId = rpc.at("params").at("message").at("messageId").as_string();
    (void)hdrs;
    return {200, Json::Object{
      {"jsonrpc", "2.0"},
      {"id", rpc.at("id")},
      {"result", Json::Object{
        {"task", Json::Object{
          {"id", "remote-task-1"},
          {"contextId", rpc.at("params").at("message").at("contextId")},
          {"status", Json::Object{{"state", "TASK_STATE_COMPLETED"}}},
        }},
      }},
    }};
  };
  const Json dispRes = svc.dispatch_a2a(Json::Object{
    {"dispatchId", "disp-k4-1"},
    {"agentId", "localLangChainStack"},
    {"skill", "ifrs-steward"},
    {"prompt", "check frame"},
  }, transportOk, [&](const std::string& d, const std::string& st) {
    ledgerEvents.emplace_back(d, st);
  });
  CHECK(dispRes.at("status").as_string() == "delivered" &&
          capturedUrl == "https://127.0.0.1:8090" &&
          capturedMsgId == "re:inst-pe-test-0002:disp-k4-1:1" &&
          ledgerEvents.size() == 1 && ledgerEvents[0].second == "delivered",
        "K4 dispatch_a2a resolves directory, builds deterministic messageId, and maps COMPLETED -> delivered");

  // K4 outbound dispatch: TASK_STATE_INPUT_REQUIRED -> parked
  auto transportPark = [&](const std::string&, const std::map<std::string, std::string>&, const Json& rpc) {
    return std::make_pair(200, Json::Object{
      {"jsonrpc", "2.0"},
      {"id", rpc.at("id")},
      {"result", Json::Object{
        {"task", Json::Object{
          {"id", "remote-task-2"},
          {"status", Json::Object{{"state", "TASK_STATE_INPUT_REQUIRED"}}},
        }},
      }},
    });
  };
  const Json dispPark = svc.dispatch_a2a(Json::Object{
    {"dispatchId", "disp-k4-2"},
    {"agentId", "localLangChainStack"},
  }, transportPark);
  CHECK(dispPark.at("status").as_string() == "parked", "K4 INPUT_REQUIRED maps to parked");

  // K4 ask -> parked before outbound send
  const Json dispAsk = svc.dispatch_a2a(Json::Object{
    {"dispatchId", "disp-k4-ask"},
    {"agentId", "localLangChainStack"},
    {"requiresApproval", true},
  }, transportOk);
  CHECK(dispAsk.at("status").as_string() == "parked" && !dispAsk.at("askId").as_string().empty(),
        "K4 K7 ask holds dispatch as parked before outbound send");

  // K11 boundary mTLS fail-closed when RE_TLS=on and plaintext target
  setenv("RE_TLS", "on", 1);
  const Json tlsFail = svc.dispatch_a2a(Json::Object{
    {"dispatchId", "disp-tls-fail"},
    {"targetUrl", "http://a2a-negative.invalid:8090"}, // insecure-transport: negative-test
  });
  unsetenv("RE_TLS");
  CHECK(tlsFail.at("status").as_string() == "failed" &&
          tlsFail.at("error").as_string().find("tls_profile_violation") != std::string::npos,
        "K11 RE_TLS=on refuses plaintext outbound target");

  // K5 ingress validation + commit gate
  const std::map<std::string, std::string> headers{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
  };
  const Json badFrame = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "k5-bad"},
    {"method", "SendMessage"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-k5-bad"},
        {"metadata", Json::Object{
          {kExtensionUri, Json::Object{
            {"profile", Json::Array{std::string("frame")}},
            {"dispatch", Json::Object{{"dispatchId", "d-k5-bad"}}},
            {"frame", Json::Object{{"assetId", "a1"}}},
          }},
        }},
      }},
    }},
  };
  auto [badSt, badBody] = svc.handle_rpc(headers, badFrame);
  CHECK(badSt == 400 && badBody.at("error").is_object(), "K5 rejects incomplete frame profile");

  int commitCount = 0;
  const Json goodCommit = Json::Object{
    {"jsonrpc", "2.0"},
    {"id", "k5-commit"},
    {"method", "SendMessage"},
    {"params", Json::Object{
      {"message", Json::Object{
        {"messageId", "m-k5-commit"},
        {"contextId", "sess-k5"},
        {"parts", Json::Array{Json::Object{{"data", Json::Object{{"values", Json::Object{{"risk", 0.5}}}}}}}},
        {"metadata", Json::Object{
          {kExtensionUri, Json::Object{
            {"profile", Json::Array{std::string("dispatch"), std::string("frame")}},
            {"dispatch", Json::Object{{"dispatchId", "d-k5-commit"}}},
            {"frame", Json::Object{
              {"assetId", "asset-k5"},
              {"continuation", Json::Object{{"continuationId", "k1"}, {"generation", 1}}},
            }},
          }},
        }},
      }},
    }},
  };
  auto [cSt, cBody] = svc.handle_rpc(headers, goodCommit, {}, [&](const Json& vals, const Json&) {
    if (vals.at("risk").as_number() == 0.5) ++commitCount;
  });
  CHECK(cSt == 200 && cBody.at("result").at("committed").as_bool() && commitCount == 1,
        "K5 SendMessage + valid frame invokes steps/memoryStore commit gate callback");

  // K10 MCP wrapping
  const Json mcpRes = svc.wrap_mcp_call("sess-mcp-1", "resources/read", Json::Object{{"uri", "https://pod.test/a.ttl"}},
                                        [](const std::string& m, const Json&) {
                                          return Json::Object{{"method", m}, {"ok", true}};
                                        });
  CHECK(mcpRes.at("allowed").as_bool() && mcpRes.at("hook").as_string() == "protocols/MCP/resources/read",
        "K10 wrap_mcp_call gates resources/read under protocols/MCP/*");

  const Json mcpTool = svc.wrap_mcp_call("sess-mcp-1", "tools/call", Json::Object{{"name", "ifrs.lookup"}});
  CHECK(mcpTool.at("allowed").as_bool() && mcpTool.at("hook").as_string() == "steps/toolCallRequest",
        "K10 wrap_mcp_call routes tools/call through steps/toolCallRequest + steps/toolCallResult");

  // K9 Telemetry & AgBOM
  const Json st = svc.status_json();
  CHECK(st.at("telemetry").at("dispatchesTotal").as_number() >= 3 &&
          st.at("telemetry").at("mcpCallsTotal").as_number() >= 2 &&
          st.at("telemetry").at("commitsAllowed").as_number() >= 1 &&
          st.at("agbom").at("mcpWrapped").as_bool() &&
          st.at("directory").at("agents").is_array(),
        "K9 status_json exposes telemetry counters, agbom, and directory agents");
  const Json& tel = st.at("telemetry");
  CHECK(tel.at("dispatchesTotal").as_number() ==
            tel.at("dispatchesDelivered").as_number() + tel.at("dispatchesParked").as_number() +
                tel.at("dispatchesFailed").as_number() &&
          tel.at("dispatchesDelivered").as_number() >= 1 && tel.at("dispatchesParked").as_number() >= 2 &&
          tel.at("dispatchesFailed").as_number() >= 1,
        "#1226 every dispatch counts once in total and once in exactly one outcome");
}

std::string key_list(const Json& obj) {
  std::string out;
  for (const auto& [k, _] : obj.object()) out += (out.empty() ? "" : ",") + k;
  return out;
}

// RealityEngine_CI#1226 (owner ruling 2026-12-29): the default policy is
// A2A_FRAMEWORK_SPEC 7.2's document (golden vector V-G6), and a2a/status has
// exactly SURFACE_SPEC's key sets.
// RealityEngine_CI#1229, A2A_FRAMEWORK_SPEC 7.3 (golden vector V-G7): the five
// pre-send hooks are decided in order; deny/ask/defer stop the dispatch at that
// hook and no later hook is decided; modify carries its redaction to the send.
void test_egress_pre_send_sequence_1229() {
  const std::vector<std::string> hooks{"steps/sessionStart", "steps/agentTrigger", "steps/userMessage",
                                       "steps/turnStart", "steps/toolCallRequest"};
  auto rule = [](const std::string& disp, const std::string& hook, Json::Object extra) {
    const std::string shortName = hook.substr(hook.find('/') + 1);
    Json::Object then{{"disposition", disp}, {"reason", disp + "-at-" + shortName}};
    for (auto& [k, v] : extra) then[k] = v;
    return Json(Json::Object{
        {"id", disp + "-" + shortName}, {"hook", hook},
        {"when", Json::Object{{"field", "extension.dispatch.skill"}, {"op", "eq"}, {"value", disp + "@" + shortName}}},
        {"then", Json(then)}});
  };
  Json::Array rules;
  for (const auto& h : hooks) rules.push_back(rule("deny", h, {}));
  rules.push_back(rule("ask", "steps/agentTrigger", {}));
  rules.push_back(rule("defer", "steps/turnStart", {{"deferMs", 5000.0}}));
  rules.push_back(rule("modify", "steps/userMessage", {{"redact", Json::Array{std::string("prompt.text")}}}));
  rules.push_back(Json(Json::Object{
      {"id", "deny-redacted-prompt"}, {"hook", "steps/toolCallRequest"},
      {"when", Json::Object{{"field", "prompt.text"}, {"op", "eq"}, {"value", "[REDACTED]"}}},
      {"then", Json::Object{{"disposition", "deny"}, {"reason", "saw-redacted-prompt"}}}}));
  const Json policy = Json::Object{
      {"policyVersion", "re-a2a-policy-v0.1"},
      {"default", Json::Object{{"disposition", "allow"}, {"reason", "default-allow"}}},
      {"rules", Json(rules)}};
  CHECK(policy_digest(policy) == "f9e51d27c0d3859f2049a94da3c1d4bdbbb7f0ea4aee2f96ba42e00f73146bb6",
        "#1229 V-G7 policy digest");

  A2AService svc("inst-cpp-1229", 5300);
  svc.set_policy(policy);
  std::string sentPrompt;
  auto transport = [&](const std::string&, const std::map<std::string, std::string>&, const Json& rpc) {
    sentPrompt = rpc.at("params").at("message").at("parts").array()[0].at("text").as_string();
    return std::make_pair(200, Json(Json::Object{{"jsonrpc", "2.0"}, {"id", rpc.at("id")},
        {"result", Json::Object{{"task", Json::Object{{"id", "t"},
            {"status", Json::Object{{"state", "TASK_STATE_COMPLETED"}}}}}}}}));
  };
  auto allows = [&]() { return svc.status_json().at("telemetry").at("decisionsAllow").as_number(); };
  int n = 0;
  auto dispatch = [&](const std::string& skill) {
    return svc.dispatch_a2a(Json::Object{{"dispatchId", "disp-1229-" + std::to_string(++n)},
        {"targetUrl", "https://agent.localhost/a2a"}, {"agentId", "agent-1"},
        {"skill", skill}, {"prompt", "Execute RealityEngine step"}}, transport);
  };

  double before = allows();
  // Five pre-send allows, then toolCallResult's allow on the reply.
  CHECK(dispatch("respond").at("status").as_string() == "delivered" && allows() - before == 6,
        "#1229 all-allow decides all five pre-send hooks, then sends");
  for (size_t i = 0; i < hooks.size(); ++i) {
    const std::string shortName = hooks[i].substr(6);
    before = allows();
    const Json out = dispatch("deny@" + shortName);
    CHECK(out.at("status").as_string() == "failed" &&
              out.at("error").as_string() == "acs:deny:" + hooks[i] + ":deny-at-" + shortName &&
              allows() - before == static_cast<double>(i),
          "#1229 deny at " + hooks[i] + " stops there with exactly the earlier hooks decided");
  }
  before = allows();
  const Json asked = dispatch("ask@agentTrigger");
  bool askHook = false;
  const Json pending = svc.list_asks("pending");
  for (const auto& a : pending.at("asks").array()) {
    if (a.at("askId").as_string() == asked.at("askId").as_string()) askHook = a.at("hook").as_string() == "steps/agentTrigger";
  }
  CHECK(asked.at("status").as_string() == "parked" && askHook && allows() - before == 1,
        "#1229 ask at agentTrigger parks before userMessage, the ask naming its hook");
  before = allows();
  const Json deferred = dispatch("defer@turnStart");
  CHECK(deferred.at("status").as_string() == "parked" && deferred.at("decision").at("hook").as_string() == "steps/turnStart" &&
            allows() - before == 3,
        "#1229 defer at turnStart parks before toolCallRequest");
  const Json modified = dispatch("modify@userMessage");
  CHECK(modified.at("status").as_string() == "failed" &&
            modified.at("error").as_string() == "acs:deny:steps/toolCallRequest:saw-redacted-prompt",
        "#1229 modify at userMessage carries the redaction to toolCallRequest");
}

void test_default_policy_and_status_shape_1226() {
  const Json def = A2AService::default_policy();
  CHECK(policy_digest(def) == "f01637e5cc69704e65bab224499794708f55abb727ef1cdb955190055963d348",
        "#1226 default policy digest is A2A_FRAMEWORK_SPEC 7.2's");
  const Json clock = Json::Object{{"instance", "inst-cpp-1-0001"}, {"lamport", 300.0}, {"step", 1.0}};
  for (const std::string hook : {"steps/agentTrigger", "steps/userMessage", "steps/toolCallRequest", "steps/memoryStore"}) {
    for (const bool req : {true, false}) {
      const Json payload = Json::Object{
          {"request", Json::Object{{"requestId", "req-default"}, {"sessionId", "disp-default"}}},
          {"caller", Json::Object{{"service", "localLangChainStack"}}},
          {"extension", Json::Object{{"dispatch", Json::Object{{"dispatchId", "disp-default"}, {"requiresApproval", req}}}}},
      };
      const std::string want = req && hook != "steps/memoryStore" ? "ask" : "allow";
      CHECK(evaluate_policy(def, hook, payload, &clock, nullptr, 0).decision.at("disposition").as_string() == want,
            "#1226 default policy at " + hook + (req ? " (approval)" : " (no approval)"));
    }
  }

  A2AService svc("inst-cpp-status-1226", 5300);
  svc.set_policy(def);
  const Json st = svc.status_json();
  CHECK(key_list(st) == "a2aVersion,acsVersion,agbom,directory,enabled,instanceUuid,openSessions,participation,policyDigest,reA2aVersion,telemetry",
        "#1226 status keys: " + key_list(st));
  CHECK(key_list(st.at("agbom")) == "a2aVersion,acsVersion,boundaryTlsProfile,directoryAgents,mcpWrapped,policyDigest,reA2aVersion,tlsProfile",
        "#1226 agbom keys: " + key_list(st.at("agbom")));
  CHECK(key_list(st.at("telemetry")) == "commitsAllowed,commitsDenied,decisionsAllow,decisionsAsk,decisionsDeny,dispatchesDelivered,dispatchesFailed,dispatchesParked,dispatchesTotal,ingressCommitted,ingressTotal,mcpCallsTotal",
        "#1226 telemetry keys: " + key_list(st.at("telemetry")));
  svc.set_policy(Json::Object{{"rules", Json::Array{}}});
  CHECK(svc.status_json().at("policyError").is_string(),
        "#1226 policyError present once a configured policy fails to load");
}

void test_aauth_16_foreign_origin_attribution_287() {
  const std::string ownUuid = "11111111-1111-4111-8111-111111111111";
  const std::string foreignUuidA = "22222222-2222-4222-8222-222222222222";
  const std::string foreignUrnA = "urn:uuid:" + foreignUuidA;
  const std::string foreignUuidB = "33333333-3333-4333-8333-333333333333";
  const std::string foreignUrnB = "urn:uuid:" + foreignUuidB;

  A2AService svc(ownUuid, 5300);
  svc.set_policy(A2AService::default_policy());
  reality::PerceptionEngine pe;

  // Seed a locally owned Source with id/sensorId "asset-shared"
  reality::SourceConfig localSeed;
  localSeed.kind = "sensor";
  localSeed.id = "asset-shared";
  localSeed.sensorId = "asset-shared";
  localSeed.name = "local-asset-shared";
  localSeed.region = {0, 1};
  localSeed.lastValue = {0.9};
  localSeed.lastUpdated = reality::now_ms();
  localSeed.ttlMs = 30000;
  localSeed.origin = "localai";
  pe.add_source(localSeed);

  auto makeRpc = [](const std::string& id, const std::string& assetId, const std::string& contId,
                    double gen, const std::string& frameInst, double val, bool reqApproval = false) {
    Json::Object dispatchObj{
      {"dispatchId", "disp-" + id},
      {"sensorId", assetId},
      {"requiresApproval", reqApproval},
    };
    Json::Object frameObj{
      {"assetId", assetId},
      {"instanceUuid", frameInst},
      {"continuation", Json::Object{{"continuationId", contId}, {"generation", gen}}},
    };
    return Json(Json::Object{
      {"jsonrpc", "2.0"},
      {"id", id},
      {"method", "SendMessage"},
      {"params", Json::Object{
        {"message", Json::Object{
          {"messageId", "m-" + id},
          {"contextId", "sess-shared"},
          {"parts", Json::Array{Json::Object{{"data", Json::Object{{"values", Json::Object{{"score", val}}}}}}}},
          {"metadata", Json::Object{{kExtensionUri, Json::Object{
            {"profile", Json::Array{"dispatch", "frame"}},
            {"dispatch", Json(dispatchObj)},
            {"frame", Json(frameObj)},
          }}}},
        }},
      }},
    });
  };

  auto commitCb = [&](const Json& values, const Json& ext, const OriginAttribution& origin) {
    (void)pe.register_a2a_ingress_source(values, ext, origin.originInstance, origin.foreignOrigin);
  };

  // 1. Own-instance ingress (no X-AAuth-Origin-Instance)
  const std::map<std::string, std::string> localHdrs{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Verified", "true"},
  };
  auto [localSt, localRes] = svc.handle_rpc(
    localHdrs, makeRpc("local-1", "asset-local", "k-1", 1.0, ownUuid, 0.75), {}, {}, commitCb);
  CHECK(localSt == 200, "#287 own-instance ingress returns 200");
  CHECK(!localRes.at("result").object().count("foreignOrigin"), "#287 own-instance omits foreignOrigin");
  auto localSrc = pe.get_source("asset-local");
  CHECK(localSrc.has_value() && !localSrc->foreignOrigin && localSrc->origin == "a2a",
        "#287 own-instance registers local Source");

  // Also record a local frame for "asset-shared:k-1" at generation 1
  auto [localSharedSt, _ls] = svc.handle_rpc(
    localHdrs, makeRpc("local-shared", "asset-shared", "k-1", 1.0, ownUuid, 0.9), {}, {}, {});
  CHECK(localSharedSt == 200, "#287 local frame for asset-shared recorded");

  // 2. Unverified X-AAuth-Origin-Instance (X-AAuth-Verified missing or false) MUST be ignored
  const std::map<std::string, std::string> unverifiedHdrs{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Origin-Instance", foreignUrnA},
  };
  auto [unvSt, unvRes] = svc.handle_rpc(
    unverifiedHdrs, makeRpc("unv-1", "asset-unv", "k-unv", 1.0, ownUuid, 0.5), {}, {}, commitCb);
  CHECK(unvSt == 200 && !unvRes.at("result").object().count("foreignOrigin"),
        "#287 unverified X-AAuth-Origin-Instance is ignored");

  // 3. Verified self-URN is treated as own-instance, not foreign
  const std::map<std::string, std::string> selfHdrs{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Verified", "true"},
    {"X-AAuth-Origin-Instance", "urn:uuid:" + ownUuid},
  };
  auto [selfSt, selfRes] = svc.handle_rpc(
    selfHdrs, makeRpc("self-1", "asset-self", "k-self", 1.0, ownUuid, 0.4), {}, {}, commitCb);
  CHECK(selfSt == 200 && !selfRes.at("result").object().count("foreignOrigin"),
        "#287 verified self-URN treated as own-instance");

  // 4. Verified malformed X-AAuth-Origin-Instance refused 400
  const std::map<std::string, std::string> badOriginHdrs{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Verified", "true"},
    {"X-AAuth-Origin-Instance", "not-a-valid-urn"},
  };
  auto [badSt, badRes] = svc.handle_rpc(
    badOriginHdrs, makeRpc("bad-1", "asset-bad", "k-bad", 1.0, ownUuid, 0.1), {}, {}, commitCb);
  CHECK(badSt == 400 && badRes.at("error").at("message").as_string() == "invalid_origin_instance",
        "#287 malformed verified X-AAuth-Origin-Instance refused 400");

  // 5. Verified cross-instance ingress with colliding assetId/sensorId/continuationId
  const std::map<std::string, std::string> foreignHdrsA{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Verified", "true"},
    {"X-AAuth-Origin-Instance", foreignUrnA},
    {"X-AAuth-Agent-Sub", "aauth:peer@agents.realityengine.local"},
  };
  const std::string preservedFrameInst = "44444444-4444-4444-8444-444444444444";
  auto [fStA, fResA] = svc.handle_rpc(
    foreignHdrsA, makeRpc("foreign-a", "asset-shared", "k-1", 9.0, preservedFrameInst, 0.2), {}, {}, commitCb);
  CHECK(fStA == 200, "#287 verified foreign ingress returns 200");
  CHECK(fResA.at("result").at("foreignOrigin").as_bool() &&
        fResA.at("result").at("originInstance").as_string() == foreignUrnA,
        "#287 result attributed to foreign instance URN");
  const Json& fTask = fResA.at("result").at("task");
  CHECK(fTask.at("foreignOrigin").as_bool() &&
        fTask.at("originInstance").as_string() == foreignUrnA,
        "#287 task attributed to foreign instance URN");
  // Frame members preserved byte-identical (no rewriting of instanceUuid or continuation)
  const Json& artExt = fTask.at("artifacts").array()[0].at("metadata").at(kExtensionUri);
  CHECK(artExt.at("frame").at("instanceUuid").as_string() == preservedFrameInst &&
        artExt.at("frame").at("continuation").at("continuationId").as_string() == "k-1" &&
        artExt.at("frame").at("continuation").at("generation").as_number() == 9.0,
        "#287 re-a2a-v0.1 frame members preserved unchanged");

  // Local Source untouched, foreign Source isolated and attributed
  auto stillLocal = pe.get_source("asset-shared");
  CHECK(stillLocal.has_value() && !stillLocal->foreignOrigin &&
        stillLocal->origin == "localai" && stillLocal->lastValue == reality::Vector{0.9},
        "#287 local Source not overwritten by colliding foreign ingress");
  const std::string expectedForeignSrcId = "foreign:" + foreignUuidA + ":asset-shared";
  auto foreignSrcA = pe.get_source(expectedForeignSrcId);
  CHECK(foreignSrcA.has_value() && foreignSrcA->foreignOrigin &&
        foreignSrcA->originInstance == foreignUrnA &&
        foreignSrcA->origin == ("a2a.foreign." + foreignUuidA) &&
        foreignSrcA->lastValue == reality::Vector{0.2},
        "#287 foreign Source registered isolated with foreignOrigin + originInstance");

  // Ownership conflict guard: direct overwrite of local Source with foreign Source refused
  bool threwConflict = false;
  try {
    reality::SourceConfig conflicting = *foreignSrcA;
    conflicting.id = "asset-shared";
    pe.add_source(conflicting);
  } catch (const std::invalid_argument&) {
    threwConflict = true;
  }
  CHECK(threwConflict, "#287 PerceptionEngine::add_source refuses local/foreign ownership conflict");

  // Frame isolation: local frame and foreign frame coexist without merging/overwriting
  const Json frames = svc.inbound_frames_json();
  const Json& localFrameRec = frames.at("local:asset-shared:k-1");
  const Json& foreignFrameRec = frames.at("foreign:" + foreignUrnA + ":asset-shared:k-1");
  CHECK(localFrameRec.at("ownerInstance").as_string() == ownUuid &&
        !localFrameRec.at("foreignOrigin").as_bool() &&
        localFrameRec.at("frame").at("continuation").at("generation").as_number() == 1.0,
        "#287 local frame untouched by colliding foreign frame");
  CHECK(foreignFrameRec.at("ownerInstance").as_string() == foreignUrnA &&
        foreignFrameRec.at("originInstance").as_string() == foreignUrnA &&
        foreignFrameRec.at("foreignOrigin").as_bool() &&
        foreignFrameRec.at("frame").at("instanceUuid").as_string() == preservedFrameInst &&
        foreignFrameRec.at("frame").at("continuation").at("generation").as_number() == 9.0,
        "#287 foreign frame isolated and preserved unchanged");

  // Ask attribution for foreign ingress: preparer is foreign URN, never own instanceUuid
  auto [askSt, askRes] = svc.handle_rpc(
    foreignHdrsA, makeRpc("foreign-ask", "asset-ask", "k-ask", 2.0, preservedFrameInst, 0.3, true));
  CHECK(askSt == 200 && askRes.at("result").at("originInstance").as_string() == foreignUrnA,
        "#287 foreign ask attributed to foreign instance URN");
  const Json pending = svc.list_asks("pending");
  bool foundForeignAsk = false;
  for (const auto& a : pending.at("asks").array()) {
    if (a.at("askId").as_string() == askRes.at("result").at("askId").as_string()) {
      foundForeignAsk = (a.at("preparer").as_string() == foreignUrnA &&
                         a.at("originInstance").as_string() == foreignUrnA &&
                         a.at("foreignOrigin").as_bool());
    }
  }
  CHECK(foundForeignAsk, "#287 ask preparer and originInstance use foreign URN, never own instanceUuid");

  // Second foreign instance isolated from first foreign instance and local
  const std::map<std::string, std::string> foreignHdrsB{
    {"A2A-Version", "1.0"},
    {"A2A-Extensions", kExtensionUri},
    {"X-AAuth-Verified", "true"},
    {"X-AAuth-Origin-Instance", foreignUrnB},
  };
  auto [fStB, _fb] = svc.handle_rpc(
    foreignHdrsB, makeRpc("foreign-b", "asset-shared", "k-1", 12.0, foreignUuidB, 0.6), {}, {}, commitCb);
  CHECK(fStB == 200 && pe.get_source("foreign:" + foreignUuidB + ":asset-shared").has_value() &&
        pe.get_source(expectedForeignSrcId)->lastValue == reality::Vector{0.2},
        "#287 distinct foreign instances remain isolated from each other and local");
}

} // namespace

int main() {
  test_jcs_and_audit_verdict();
  test_policy_evaluation();
  test_k2_service_routes_and_asks();
  test_k4_k6_k9_k10_k11_remainder();
  test_default_policy_and_status_shape_1226();
  test_egress_pre_send_sequence_1229();
  test_aauth_16_foreign_origin_attribution_287();
  std::cout << (failures ? "FAILED: " : "PASSED: ") << failures << " failure(s)\n";
  return failures ? 1 : 0;
}
