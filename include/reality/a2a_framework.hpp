#pragma once

#include "reality/json.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace reality::a2a {

using Json = reality::json::Value;

inline constexpr const char* kReA2aVersion = "re-a2a-v0.1";
inline constexpr const char* kA2aVersion = "1.0.1";
inline constexpr const char* kAcsVersion = "0.1.5";
inline constexpr const char* kPolicyVersion = "re-a2a-policy-v0.1";
inline constexpr const char* kExtensionUri =
  "https://github.com/jateeter/RealityEngine_CI/blob/re-a2a-v0.1/docs/A2A_FRAMEWORK_SPEC.md";
inline constexpr const char* kGenesisPrevHash =
  "0000000000000000000000000000000000000000000000000000000000000000";

// ── K8 Crypto & Audit Chain ─────────────────────────────────────────────────

std::string to_lower_hex(const std::vector<uint8_t>& bytes);
std::vector<uint8_t> from_hex(const std::string& hex);
std::vector<uint8_t> sha256_raw(const std::string& bytes);
std::string sha256_jcs(const Json& value);
std::vector<uint8_t> random_bytes(size_t len);

std::vector<uint8_t> hmac_sha256_raw(const std::vector<uint8_t>& key, const std::string& msg);
std::string hmac_sha256_jcs(const std::vector<uint8_t>& key, const Json& value);
bool constant_time_hex_equal(const std::string& a, const std::string& b);

std::vector<uint8_t> hkdf_sha256(const std::vector<uint8_t>& ikm,
                                 const std::string& info,
                                 size_t length = 32,
                                 const std::vector<uint8_t>& salt = {});
std::vector<uint8_t> derive_session_key(const std::vector<uint8_t>& masterKey,
                                        const std::string& sessionId);

std::string sign_instance_verdict(const std::vector<uint8_t>& instanceKey, const Json& votePayload);
bool verify_instance_verdict(const std::vector<uint8_t>& instanceKey,
                             const Json& votePayload,
                             const std::string& signatureHex);

Json build_audit_chain(const Json::Array& steps,
                       const std::vector<uint8_t>* sessionKey = nullptr);
std::vector<std::string> verify_audit_chain(const Json::Array& entries,
                                            const std::vector<uint8_t>* sessionKey = nullptr);

// ── K7 Governance Policy Evaluator ──────────────────────────────────────────

struct ReplayCache {
  std::set<std::string> requestIds;
  std::set<std::string> nonces;
};

struct EvalResult {
  Json decision;
  Json effectivePayload;
};

std::vector<std::string> validate_policy(const Json& policy,
                                         bool allowRuntimeModifyCheck = false);
std::string policy_digest(const Json& policy);

EvalResult evaluate_policy(const std::optional<Json>& policy,
                           const std::string& hook,
                           const Json& payload,
                           const Json* clock = nullptr,
                           ReplayCache* replayCache = nullptr,
                           std::optional<long long> nowMs = std::nullopt,
                           long long skewMs = 30000,
                           long long deferMaxMs = 86400000,
                           const std::string& simulateError = "");

struct OriginAttribution {
  bool foreignOrigin = false;
  std::string originInstance;
  std::string originUuid;
  std::string agentSub;
  std::string error;
};

// ── In-Process K2 A2A Service ───────────────────────────────────────────────

class A2AService {
public:
  using DispatchStatusCallback = std::function<void(const std::string& dispatchId, const std::string& status)>;
  using CommitIngressCallback = std::function<void(const Json& values, const Json& extension)>;
  using AttributedCommitIngressCallback = std::function<void(const Json& values, const Json& extension, const OriginAttribution& origin)>;
  using OutboundTransport = std::function<std::pair<int, Json>(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const Json& rpcBody)>;
  using McpExecutor = std::function<Json(const std::string& method, const Json& params)>;

  explicit A2AService(std::string instanceUuid, int listenPort = 5300);

  static Json default_policy();

  void set_policy(const Json& policy);
  void load_directory(const std::string& path = "");
  std::optional<Json> resolve_agent(const std::string& agentId) const;
  std::string instance_uuid() const { return instanceUuid_; }
  bool enabled() const { return enabled_; }
  std::string current_policy_digest() const;

  Json agent_card(const std::string& baseUrl) const;
  Json status_json() const;
  Json list_asks(const std::string& statusFilter = "") const;
  Json inbound_frames_json() const;
  OriginAttribution resolve_origin_attribution(const std::map<std::string, std::string>& headers) const;

  std::pair<int, Json> resolve_ask(const std::string& askId,
                                   const Json& body,
                                   const DispatchStatusCallback& onDispatchStatus = {});

  std::pair<int, Json> handle_rpc(const std::map<std::string, std::string>& headers,
                                  const Json& body,
                                  const DispatchStatusCallback& onDispatchStatus = {},
                                  const CommitIngressCallback& onCommitIngress = {},
                                  const AttributedCommitIngressCallback& onAttributedCommitIngress = {});

  Json dispatch_a2a(const Json& request,
                    const OutboundTransport& transport = {},
                    const DispatchStatusCallback& onDispatchStatus = {});

  Json wrap_mcp_call(const std::string& sessionId,
                     const std::string& mcpMethod,
                     const Json& params = Json(Json::Object{}),
                     const McpExecutor& executor = {});

  std::vector<uint8_t> master_key() const;

private:
  std::string instanceUuid_;
  int listenPort_;
  bool enabled_ = true;
  std::string directoryPath_;
  size_t directoryAgentCount_ = 0;
  std::map<std::string, Json> directoryAgents_;

  mutable std::mutex mutex_;
  std::optional<Json> policy_;
  std::string policyError_;
  std::string policyDigest_;
  std::vector<uint8_t> masterKey_;
  ReplayCache replayCache_;
  std::map<std::string, Json::Array> sessionChains_;
  std::map<std::string, Json> asks_;
  std::vector<std::string> askOrder_;
  std::map<std::string, Json> tasks_;
  std::vector<std::string> taskOrder_;
  std::map<std::string, Json> inboundFrames_;
  std::vector<std::string> inboundFrameOrder_;
  long long sequenceCounter_ = 0;
  long long dispatchesTotal_ = 0;
  long long decisionsAllow_ = 0;
  long long decisionsDeny_ = 0;
  long long decisionsAsk_ = 0;
  long long mcpCallsTotal_ = 0;
  long long commitsAllowed_ = 0;
  long long commitsDenied_ = 0;
  long long dispatchesDelivered_ = 0;
  long long dispatchesParked_ = 0;
  long long dispatchesFailed_ = 0;
  long long ingressTotal_ = 0;
  long long ingressCommitted_ = 0;

  void load_from_env();
  Json dispatch_a2a_uncounted(const Json& request,
                              const OutboundTransport& transport,
                              const DispatchStatusCallback& onDispatchStatus);
  void record_disposition_metric_locked(const std::string& disposition);
  static bool is_non_neg_int(const Json& val);
  static std::string validate_frame_profile(const Json& ext);
  Json append_session_audit_locked(const std::string& sessionId,
                                   const std::string& hook,
                                   const Json& requestPayload,
                                   const Json& decision,
                                   const Json& clock);
  static bool contains_forbidden_token_key(const Json& node);
  static std::optional<std::string> header_ci(const std::map<std::string, std::string>& headers,
                                              const std::string& targetLower);
  static Json jsonrpc_error(const Json& id, int code, const std::string& message, const Json& data = Json(nullptr));
  static Json jsonrpc_ok(const Json& id, const Json& result);
};

} // namespace reality::a2a
