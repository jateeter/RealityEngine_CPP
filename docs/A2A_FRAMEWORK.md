> Authority: RealityEngine_CI `docs/A2A_FRAMEWORK_SPEC.md`, version
> `re-a2a-v0.1`. Where this document and the specification differ, the
> specification wins, and the difference is a defect here.

# RealityEngine_CPP A2A Framework Resolution

- **Pinned Versions:** `re-a2a-v0.1` | A2A `1.0.1` | OWASP ACS `0.1.5` | RFC 8785 JCS
- **Specification Tag:** [re-a2a-v0.1](https://github.com/jateeter/RealityEngine_CI/blob/re-a2a-v0.1/docs/A2A_FRAMEWORK_SPEC.md)
- **Conformance Verification:** `python3 ../RealityEngine_CI/conformance/a2a/harness/driver.py --pe-url <pe_url>`

## In-Process Interface Mapping (§ 3)
- **Agent directory (`resolve`):** `reality::a2a::A2AService::load_directory` in `src/a2a_framework.cpp` reading `RE_A2A_DIRECTORY_PATH` (fallback `INTEGRATIONS_CONFIG` / `config/integrations.json`).
- **Ingress & JSON-RPC handler (`accept`):** `reality::a2a::A2AService::handle_rpc` mounted on `POST /a2a`, plus `GET /.well-known/agent-card.json`, `GET /api/integrations/a2a/status`, `GET /api/integrations/a2a/asks`, and `POST /api/integrations/a2a/asks/:id` in `src/perception_engine_server.cpp`.
- **Governance port (`decide`):** `reality::a2a::validate_policy` / `reality::a2a::evaluate_policy` (`re-a2a-policy-v0.1` fail-closed table evaluator, replay cache, forbidden field checks, `modify_unsupported` / `modify_immutable_field_refused`).
- **Audit (`open`/`append`/`seal` + verdict sign):** `reality::a2a::derive_session_key`, `build_audit_chain`, `verify_audit_chain`, and `sign_instance_verdict` / `verify_instance_verdict` reusing `reality::kline::jcs`, `reality::kline::sha256_hex`, and OpenSSL `HMAC` / `RAND_bytes`.
- **Dispatch ledger status transitions:** `update_dispatch_record` (`PATCH /api/dispatch/records/:id`) supports `parked` and `unparked` dispositions triggered by `ask` and `POST /api/integrations/a2a/asks/:id`.

## Recorded Deviations (if any)
- None.
