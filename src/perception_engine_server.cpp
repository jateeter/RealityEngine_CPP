#include "reality/clone_composition.hpp"
#include "reality/a2a_framework.hpp"
#include "reality/http.hpp"
#include "reality/participant_clock.hpp"
#include "reality/isre.hpp"
#include "reality/kline.hpp"
#include "reality/mqtt_bridge.hpp"
#include "reality/reality.hpp"
#include "reality/vector_aggregator.hpp"

#include <cstdlib>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

using namespace reality;

namespace {

namespace fs = std::filesystem;

struct LocalAISensorSpec {
  std::string sensorId;
  std::string name;
  RegionMapping region;
  long ttlMs = 30000;
};

const std::vector<LocalAISensorSpec>& localai_sensor_specs() {
  static const std::vector<LocalAISensorSpec> specs{
    {"localai_rag_retrieval", "localai/rag_retrieval", {52, 4}, 30000},
    {"localai_rag_grading", "localai/rag_grading", {56, 4}, 30000},
    {"localai_agent_activity", "localai/agent_activity", {64, 4}, 30000},
  };
  return specs;
}

const std::vector<std::string>& localai_machine_files() {
  static const std::vector<std::string> files{
    "rag_corrective_cycle.json",
    "session_rag_context.json",
    "session_agent_context.json",
    "ai_load_bridge.json",
    "agent_activity_classifier.json",
  };
  return files;
}

bool truthy_env(const char* value) {
  if (!value) return false;
  std::string v(value);
  return v == "1" || v == "true" || v == "TRUE" || v == "yes" || v == "YES";
}

// PE_SOURCE_BOOTSTRAP — whether the corpus test integration registers itself at
// boot. Mirrors startUniverse.sh's --pe-source-bootstrap=auto|off, so "auto" is
// accepted alongside the usual truthy spellings.
//
// **Default on.** Interning a machine's `inputSequences` as a test source over
// its own region is part of ingesting the machine, not an optional extra: those
// sources are what compose the ISRE seed queue the engines are driven with. A
// runtime holding a corpus but no test sources has nothing to be presented
// with, and a parity comparison against it measures a synthetic stimulus rather
// than the corpus's own.
//
// An earlier revision defaulted this off, reasoning that declaration is a
// registration event and an unconfigured runtime has registered nothing. That
// reasoning holds for *integrations* — MQTT, ACP, HealthKit — which are
// external and must opt in. The corpus test sources are not an external
// integration; they arrive with the machines.
//
// Set it to `off` to suppress boot-time interning, which is what a harness
// driving its own per-iteration bootstrap wants (test-corpus-parity-loop.sh).
// POST /api/sources/bootstrap-from-machines is unaffected either way.
bool source_bootstrap_env(const char* value) {
  if (!value) return true;
  std::string v(value);
  if (v == "off" || v == "OFF" || v == "0" || v == "false" || v == "FALSE"
      || v == "no" || v == "NO") return false;
  return true;
}

// An empty body is an empty object. A body that is not JSON is bad input:
// http::InvalidJsonBody, answered 400 by the server (CI#691, CPP#185).
Json parse_body(const http::Request& req) {
  if (req.body.empty()) return Json::Object{};
  try {
    return json::parse(req.body);
  } catch (const std::exception& e) {
    throw http::InvalidJsonBody{e.what()};
  }
}

http::Response ok(const Json& value) {
  return http::json_response(json::stringify(value));
}

// Extracts the token from an "Authorization: Bearer <token>" header, if any.
// Header name and scheme match case-insensitively; returns "" when absent.
std::string bearer_token(const http::Request& req) {
  for (const auto& [key, value] : req.headers) {
    std::string lower_key = key;
    std::transform(lower_key.begin(), lower_key.end(), lower_key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower_key != "authorization") continue;
    if (value.size() <= 7) return "";
    std::string scheme = value.substr(0, 7);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme != "bearer ") return "";
    std::string token = value.substr(7);
    const auto start = token.find_first_not_of(' ');
    return start == std::string::npos ? std::string{} : token.substr(start);
  }
  return "";
}

struct BootstrapSummary {
  size_t created = 0;
  size_t skipped = 0;
  size_t machinesSeen = 0;
  Json::Array errors;

  Json to_json() const {
    return Json::Object{
      {"created", static_cast<double>(created)},
      {"errors", Json(errors)},
      {"machinesSeen", static_cast<double>(machinesSeen)},
      {"skipped", static_cast<double>(skipped)},
      {"success", true}
    };
  }
};

SourceConfig source_from_json(const Json& j) {
  SourceConfig s;
  s.id = j.at("id").as_string();
  s.kind = j.at("type").as_string(j.at("kind").as_string("simulated"));
  s.name = j.at("name").as_string("source");
  s.active = j.at("active").as_bool(true);
  if (j.at("region").is_object()) {
    s.region.offset = static_cast<int>(j.at("region").at("offset").as_number());
    s.region.length = static_cast<int>(j.at("region").at("length").as_number());
  }
  if (s.kind == "test") {
    s.machineId = j.at("machineId").as_string();
    s.machineName = j.at("machineName").as_string();
    s.sequenceName = j.at("sequenceName").as_string();
    s.sequenceMetadata = j.at("metadata").is_object() ? j.at("metadata") : Json::Object{};
    s.testSequence = j.at("sequence").is_object() ? j.at("sequence") : Json::Object{};
    s.loop = j.at("loop").as_bool(true);
    for (const auto& v : j.at("inputs").is_array() ? j.at("inputs").array() : Json::Array{}) s.inputs.push_back(json::to_numbers(v));
  } else if (s.kind == "sensor") {
    s.sensorId = j.at("sensorId").as_string();
    s.lastValue = json::to_numbers(j.at("lastValue"));
    s.causedBy = currentRequestClock;
    if (j.at("lastUpdated").is_number()) s.lastUpdated = static_cast<long long>(j.at("lastUpdated").as_number());
    s.ttlMs = static_cast<long>(j.at("ttlMs").as_number(5000));
    s.origin = j.at("origin").as_string("");
  } else {
    s.kind = "simulated";
    s.pattern = sim_pattern_from_string(j.at("pattern").as_string("constant"));
    s.frequency = j.at("frequency").as_number(1.0);
    s.amplitude = j.at("amplitude").as_number(1.0);
    s.dcOffset = j.at("dcOffset").as_number(0.0);
  }
  return s;
}

SourceConfig sensor_source(const LocalAISensorSpec& spec) {
  SourceConfig s;
  s.kind = "sensor";
  s.name = spec.name;
  s.region = spec.region;
  // Declared, not activated. This is registration — the localAI integration
  // saying which sensors exist — and no value has arrived yet, so the source is
  // inactive until one does. add_source() enforces the same rule, but stating
  // it here keeps the registration path honest on its own terms.
  s.active = false;
  s.sensorId = spec.sensorId;
  s.ttlMs = spec.ttlMs;
  s.origin = "localai";
  return s;
}

std::string normalize_endpoint(std::string endpoint) {
  if (endpoint.empty() || endpoint[0] != '/') endpoint = "/" + endpoint;
  auto q = endpoint.find('?');
  std::string path = q == std::string::npos ? endpoint : endpoint.substr(0, q);
  if (path.find("..") != std::string::npos || path.find("//") != std::string::npos) throw std::invalid_argument("invalid endpoint path");
  return endpoint;
}

std::string source_id_part(const std::string& value) {
  std::string out;
  for (unsigned char c : value) {
    if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    else if (!out.empty() && out.back() != '-') out.push_back('-');
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  return out.empty() ? "unnamed" : out;
}

std::string replace_all(std::string value, const std::string& needle, const std::string& replacement) {
  size_t pos = 0;
  while ((pos = value.find(needle, pos)) != std::string::npos) {
    value.replace(pos, needle.size(), replacement);
    pos += replacement.size();
  }
  return value;
}

Json merge_objects(Json base, const Json& overlay) {
  if (!base.is_object()) base = Json::Object{};
  if (!overlay.is_object()) return base;
  for (const auto& [key, value] : overlay.object()) base.object()[key] = value;
  return base;
}

std::string decode_json_pointer_token(std::string token) {
  size_t pos = 0;
  while ((pos = token.find("~1", pos)) != std::string::npos) token.replace(pos, 2, "/");
  pos = 0;
  while ((pos = token.find("~0", pos)) != std::string::npos) token.replace(pos, 2, "~");
  return token;
}

const Json* eval_json_pointer(const Json& doc, const std::string& pointer) {
  if (pointer.empty()) return &doc;
  if (pointer[0] != '/') return nullptr;
  const Json* cursor = &doc;
  size_t start = 1;
  while (true) {
    size_t slash = pointer.find('/', start);
    std::string token = decode_json_pointer_token(pointer.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
    if (!cursor) return nullptr;
    if (cursor->is_object()) {
      const auto& obj = cursor->object();
      auto it = obj.find(token);
      if (it == obj.end()) return nullptr;
      cursor = &it->second;
    } else if (cursor->is_array()) {
      if (token.empty() || token.find_first_not_of("0123456789") != std::string::npos) return nullptr;
      size_t idx = static_cast<size_t>(std::stoul(token));
      if (idx >= cursor->array().size()) return nullptr;
      cursor = &cursor->array()[idx];
    } else {
      return nullptr;
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return cursor;
}

std::string json_pointer_top_level_key(const std::string& pointer) {
  if (pointer.empty() || pointer[0] != '/') return "value";
  size_t slash = pointer.find('/', 1);
  return decode_json_pointer_token(pointer.substr(1, slash == std::string::npos ? std::string::npos : slash - 1));
}

bool scalar_to_completion_number(const Json& value, double& out) {
  if (value.is_number()) {
    out = value.as_number();
    return std::isfinite(out);
  }
  if (value.is_bool()) {
    out = value.as_bool() ? 1.0 : 0.0;
    return true;
  }
  if (value.is_string()) {
    const std::string raw = value.as_string();
    char* end = nullptr;
    out = std::strtod(raw.c_str(), &end);
    return end != raw.c_str() && end && *end == '\0' && std::isfinite(out);
  }
  return false;
}

double clamp01(double value) {
  if (!std::isfinite(value)) return 0.0;
  if (value < 0.0) return 0.0;
  if (value > 1.0) return 1.0;
  return value;
}

Json validate_completion_values_array(const Json& values) {
  if (!values.is_array()) throw std::runtime_error("provider completion values must be an array");
  Json::Array out;
  for (const auto& value : values.array()) {
    double n = 0.0;
    if (!scalar_to_completion_number(value, n)) throw std::runtime_error("provider completion value is not a finite number");
    out.emplace_back(n);
  }
  return Json(out);
}

Json response_values_from_content(const Json& contentJson) {
  if (contentJson.at("values").is_array()) return validate_completion_values_array(contentJson.at("values"));
  if (contentJson.at("completion").at("values").is_array()) return validate_completion_values_array(contentJson.at("completion").at("values"));
  return Json(nullptr);
}

Json extract_completion_values_for_mapping(const Json& contentJson, const Json& mapping) {
  const Json& extract = mapping.at("extract");
  if (!extract.is_object() || extract.at("type").as_string() != "json") {
    Json values = response_values_from_content(contentJson);
    if (!values.is_array()) throw std::runtime_error("provider response did not include completion values");
    return values;
  }

  Json::Array values;
  if (extract.at("pointers").is_array()) {
    for (const auto& item : extract.at("pointers").array()) {
      const std::string pointer = item.as_string();
      const Json* value = eval_json_pointer(contentJson, pointer);
      if (!value) throw std::runtime_error("missing required JSON pointer: " + pointer);
      double n = 0.0;
      if (!scalar_to_completion_number(*value, n)) throw std::runtime_error("JSON pointer resolved to a non-finite value: " + pointer);
      values.emplace_back(n);
    }
    return Json(values);
  }

  const std::string pointer = extract.at("pointer").as_string();
  if (!pointer.empty()) {
    const Json* value = eval_json_pointer(contentJson, pointer);
    if (!value) throw std::runtime_error("missing required JSON pointer: " + pointer);
    if (value->is_array()) return validate_completion_values_array(*value);
    double n = 0.0;
    if (!scalar_to_completion_number(*value, n)) throw std::runtime_error("JSON pointer resolved to a non-finite value: " + pointer);
    return Json(Json::Array{n});
  }

  Json fallback = response_values_from_content(contentJson);
  if (!fallback.is_array()) throw std::runtime_error("provider response did not include completion values");
  return fallback;
}

Json normalize_completion_values(Json values, const Json& mapping) {
  if (!values.is_array()) return values;
  const Json& normalize = mapping.at("normalize");
  if (!normalize.is_object()) return values;
  const std::string mode = normalize.at("mode").as_string("passthrough");
  const bool clamp = normalize.at("clamp").as_bool(false);
  Json::Array out;
  for (const auto& item : values.array()) {
    double n = item.as_number();
    if (mode == "minmax") {
      const double min = normalize.at("min").as_number();
      const double max = normalize.at("max").as_number();
      const double span = max - min;
      n = span == 0.0 ? 0.0 : (n - min) / span;
    } else if (mode == "linear") {
      n = n * normalize.at("scale").as_number(1.0) + normalize.at("offset").as_number(0.0);
    }
    out.emplace_back(clamp ? clamp01(n) : n);
  }
  return Json(out);
}

Json completion_values_from_content(const Json& contentJson, const Json& mapping) {
  if (contentJson.is_null()) throw std::runtime_error("provider response content is not valid JSON");
  Json values = mapping.is_object()
    ? extract_completion_values_for_mapping(contentJson, mapping)
    : response_values_from_content(contentJson);
  if (!values.is_array()) throw std::runtime_error("provider response did not include completion values");
  return mapping.is_object() ? normalize_completion_values(values, mapping) : values;
}

Json completion_schema_for_mapping(const Json& mapping) {
  const Json& extract = mapping.at("extract");
  if (mapping.is_object() && extract.is_object() && extract.at("type").as_string() == "json") {
    Json::Array pointers;
    if (extract.at("pointers").is_array()) pointers = extract.at("pointers").array();
    else if (extract.at("pointer").is_string()) pointers.push_back(extract.at("pointer"));
    if (!pointers.empty()) {
      Json::Object properties;
      Json::Array required;
      for (const auto& item : pointers) {
        std::string key = json_pointer_top_level_key(item.as_string());
        if (key.empty()) key = "value";
        properties[key] = Json::Object{{"type", Json::Array{"number", "boolean"}}};
        required.push_back(key);
      }
      return Json::Object{
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", Json(properties)},
        {"required", Json(required)}
      };
    }
  }
  return Json::Object{
    {"type", "object"},
    {"additionalProperties", false},
    {"properties", Json::Object{{"values", Json::Object{{"type", "array"}, {"items", Json::Object{{"type", "number"}}}}}}},
    {"required", Json::Array{"values"}}
  };
}

// For a model Ollama will not constrain with `format`: the keys that
// completion_schema_for_mapping would require, as plain words plus an example
// shape, appended to the system prompt. Built from the mapping's pointers in
// declaration order so the text is byte-identical in the LSP, Scala and
// TypeScript PEs (RealityEngine_CI docs/OLLAMA_INTEGRATION.md, "Structured
// output"): the same model must see the same prompt from every engine.
std::string completion_contract_prompt(const Json& mapping) {
  std::vector<std::string> keys;
  const Json& extract = mapping.at("extract");
  if (mapping.is_object() && extract.is_object() && extract.at("type").as_string() == "json") {
    Json::Array pointers;
    if (extract.at("pointers").is_array()) pointers = extract.at("pointers").array();
    else if (extract.at("pointer").is_string()) pointers.push_back(extract.at("pointer"));
    for (const auto& item : pointers) {
      std::string key = json_pointer_top_level_key(item.as_string());
      if (key.empty()) key = "value";
      if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
  }
  const std::string lead = "\n\nRespond with ONLY one JSON object, with no prose and no markdown fences, that has exactly ";
  if (keys.empty()) return lead + "this key, an array of numbers: values. For example: {\"values\": [0]}";
  std::string names, example;
  for (size_t i = 0; i < keys.size(); ++i) {
    if (i) { names += ", "; example += ", "; }
    names += keys[i];
    example += "\"" + keys[i] + "\": 0";
  }
  return lead + "these keys, each a number or boolean: " + names + ". For example: {" + example + "}";
}

Json openai_text_format_for_mapping(const Json& mapping) {
  return Json::Object{
    {"format", Json::Object{
      {"type", "json_schema"},
      {"name", "reality_engine_completion"},
      {"strict", true},
      {"schema", completion_schema_for_mapping(mapping)}
    }}
  };
}

std::string test_source_id(const std::string& machineId) {
  std::ostringstream out;
  out << "test-" << source_id_part(machineId);
  return out.str();
}


class PerceptionService {
public:
  PerceptionService(std::string realityUrl, std::string localAIUrl, std::string localAIMachinesDir, int vectorDimension, bool bootstrapLocalAI, int listenPort = 5300)
      : realityEngineUrl(std::move(realityUrl)),
        localAIBaseUrl(std::move(localAIUrl)),
        localAIMachinesDirectory(std::move(localAIMachinesDir)),
        listenPort_(listenPort),
        engine(vectorDimension) {
    // The boot below reads the RE (machine catalog, source bootstrap) and
    // localAI: those are sends from the PE's clock too (RealityEngine_CI#600).
    install_client_clock(participantClock);
    // A corpus machine is (re)loaded whether or not a source already claims to
    // describe it, and the resulting source is active. Nothing in an existing
    // source says whether its machine still has the same CESs, interconnections
    // or regions — a redefined machine may replace the old one entirely — so
    // skipping the rebuild keeps a source that describes a machine that no
    // longer exists. PE_SOURCE_MERGE=true restores the skip.
    if (const char* merge = std::getenv("PE_SOURCE_MERGE")) sourceMergeOnly = truthy_env(merge);
    if (const char* act = std::getenv("PE_SOURCE_ACTIVATE_ON_LOAD")) sourceActivateOnLoad = truthy_env(act);
    if (const char* boot = std::getenv("PE_SOURCE_BOOTSTRAP")) sourceBootstrapOnStart = source_bootstrap_env(boot);
    if (const char* enabled = std::getenv("TRIGGERS_ENABLED")) triggerDispatchEnabled = truthy_env(enabled);
    if (const char* mode = std::getenv("TRIGGER_DISPATCH_MODE")) triggerDispatchMode = mode;
    if (triggerDispatchMode.empty()) triggerDispatchMode = "dry-run";
    if (const char* endpoint = std::getenv("TRIGGER_GRAPHQL_URL")) triggerGraphQLEndpoint = endpoint;
    if (triggerGraphQLEndpoint.empty()) triggerGraphQLEndpoint = localAIBaseUrl + "/graphql";
    if (const char* limit = std::getenv("TRIGGER_DISPATCH_LEDGER_LIMIT")) {
      try {
        const long parsed = std::stol(limit);
        if (parsed > 0) dispatchRecordCapacity = static_cast<size_t>(parsed);
      } catch (...) { /* malformed: keep the default */ }
    }
    load_integration_registry();
    configure_ollama_from_environment();
    // The frame starter's role at boot (PE_FRAME_STARTER, PE_FRAME_ORACLE); off
    // unless configured (SURFACE_SPEC "Frame starter", #972).
    if (const char* sel = std::getenv("PE_FRAME_SELECT"); sel && *sel) {
      try {
        auto parsed = parse_frame_select(json::parse(sel));
        if (parsed) frameSelect = std::move(*parsed);
        else std::cerr << "frame starter: PE_FRAME_SELECT refused: an array of {machine, sequence?} is required\n";
      } catch (...) { std::cerr << "frame starter: PE_FRAME_SELECT is not JSON\n"; }
    }
    if (const char* role = std::getenv("PE_FRAME_STARTER"); role && *role) {
      const char* oracle = std::getenv("PE_FRAME_ORACLE");
      if (auto refused = set_frame_starter(Json(std::string(role)), oracle && *oracle ? Json(std::string(oracle)) : Json(nullptr)))
        std::cerr << "frame starter: PE_FRAME_STARTER=" << role << " refused: " << refused->second << "\n";
    }
    // No machine catalog is copied (option A, RealityEngine_CI#972): the
    // merge entry carries its fold's transformation, and trigger dispatch
    // fills a per-machine binding cache on demand (lookup_machine).
    // Declaration, on the other hand, is the corpus test integration
    // registering. It happens here only when the bootstrap flag says the
    // integration is configured; otherwise the runtime boots with zero
    // declared sources and waits for POST /api/sources/bootstrap-from-machines.
    if (sourceBootstrapOnStart) bootstrap_test_sources_from_reality();
    if (bootstrapLocalAI) {
      try {
        bootstrap_localai();
      } catch (const std::exception& e) {
        std::cerr << "localAI bootstrap skipped: " << e.what() << "\n";
      }
    }
    pushWorker = std::thread([this]() { push_worker_loop(); });
    // MQTT bridge — disabled unless MQTT_BROKER_HOST is set.  When enabled,
    // the bridge connects to the broker in its own I/O thread and forwards
    // each PUBLISH (after extract + normalize + length-validate) into
    // feed_mqtt_signal() below, which mirrors the body of the existing
    // POST /api/signals handler minus the HTTP shell.  The push trigger
    // fires an async do_push when a mapping with pushMode != "manual"
    // settles its debounce window.
    if (auto envCfg = mqtt::MqttBridge::from_environment()) {
      try {
        size_t mappingCount = envCfg->registry->size();
        mqttBridge = std::make_unique<mqtt::MqttBridge>(
          envCfg->client, std::move(envCfg->registry),
          [this](const std::string& sensorId, int offset, int length,
                 const Vector& values, long ttlMs,
                 const std::string& topic, const std::string& mappingId) {
            feed_mqtt_signal(sensorId, offset, length, values, ttlMs, topic, mappingId);
          },
          [this]() { do_push(/*includeMachineResults=*/false, /*async=*/true); });
        mqttBridge->start();
        size_t declared = declare_mqtt_sources(mqttBridge->registry());
        std::cerr << "MQTT bridge enabled — broker=" << envCfg->client.brokerHost
                  << ":" << envCfg->client.brokerPort
                  << " mappings=" << mappingCount << " declared=" << declared << "\n";
      } catch (const std::exception& e) {
        std::cerr << "MQTT bridge failed to start: " << e.what() << "\n";
        mqttBridge.reset();
      }
    }
  }

  ~PerceptionService() {
    if (mqttBridge) mqttBridge->stop();
    stop_auto();
    {
      std::lock_guard<std::mutex> lock(pushQueueMutex);
      stopPushWorker = true;
    }
    pushQueueCondition.notify_one();
    if (pushWorker.joinable()) pushWorker.join();
  }

  void mount(http::Server& server) {
    server.route("GET", "/", [](const http::Request&) {
      return ok(Json::Object{{"service", "Perception Engine (C++)"}, {"status", "running"}});
    });
    server.websocket("/ws", wsHub, [this](std::shared_ptr<http::Server::WebSocketConnection> connection) {
      connection->send(state_update_message());
    });
    server.sse("/api/events", sseHub);
    // The PE is a clock participant of its own (RealityEngine_CI#600): its
    // own UUID (PE_INSTANCE_UUID), lock and marks; every request a receive,
    // every response and every call to an internal peer -- its RE, localAI,
    // the ACP gateway -- a send.
    install_participant_clock(server, participantClock);
    // GET /api/clock: {instance, lamport, commit, step} at the newest
    // completed push, commit counting completed pushes and step globalStep.
    server.route("GET", "/api/clock", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(stateMutex);
      return ok(Json::Object{{"instance", participantClock.instance()},
                             {"lamport", static_cast<double>(lastPushClock.lamport)},
                             {"commit", static_cast<double>(lastPushClock.commit)},
                             {"step", static_cast<double>(engine.globalStep)},
                             {"headers", clock_headers_json(participantClock)}});
    });
    server.route("GET", "/api/health", [this](const http::Request&) {
      // The ISRE composition store's budget warnings, when there are any.
      Json::Object body{
        {"status", "healthy"},
        {"timestamp", static_cast<double>(now_ms())},
        {"version", "1.0.0"}
      };
      if (isreRecorder) {
        Json::Array w;
        for (const auto& s : isreRecorder->health_warnings()) w.emplace_back(s);
        if (!w.empty()) body["warnings"] = w;
      }
      return ok(body);
    });
    // Reads report state; they do not declare sources. See the note on
    // GET /api/sources below.
    server.route("GET", "/api/state", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(stateMutex);
      return ok(engine.state_json(lastPush, autoRunning, autoIntervalMs));
    });
    // Prometheus exposition — RealityEngine_Machines docs/PE_METRICS_CONTRACT.md.
    // The semantic_* block must stay byte-identical across PE runtimes after
    // normalizing the runtime label, so the writer below is deliberately
    // literal and must not be "tidied" into a different ordering or wording.
    server.route("GET", "/api/metrics", [this](const http::Request&) {
      int sources = 0;
      long long globalStep = 0;
      long long lastPushMs = 0;
      int vectorSize = 0;
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        sources = static_cast<int>(engine.get_sources().size());
        globalStep = engine.globalStep;
        // The metric stays a timestamp; it now reads the one inside the step.
        lastPushMs = lastPush.is_object() && lastPush.at("timestamp").is_number()
          ? static_cast<long long>(lastPush.at("timestamp").as_number())
          : 0;
        vectorSize = engine.vector_dimension();
      }
      return http::Response{200,
                            semantic_metrics_text(sources, globalStep, vectorSize, lastPushMs) +
                              mqtt_metrics_text(),
                            "text/plain; charset=utf-8"};
    });
    server.route("GET", "/api/integrations/localai/status", [this](const http::Request&) {
      return ok(localai_status());
    });
    server.route("GET", "/api/integrations/localai/catalog", [this](const http::Request&) {
      return ok(localai_catalog());
    });
    server.route("POST", "/api/integrations/localai/bootstrap", [this](const http::Request&) {
      return ok(bootstrap_localai());
    });
    server.route("POST", "/api/integrations/localai/invoke", [this](const http::Request& req) {
      return invoke_localai(parse_body(req));
    });
    server.route("GET", "/api/integrations/localai/ledger", [this](const http::Request&) {
      return ok(localai_ledger());
    });
    server.route("GET", "/api/integrations/ollama/status", [this](const http::Request&) {
      return ok(ollama_status());
    });
    server.route("POST", "/api/integrations/ollama/dispatch", [this](const http::Request& req) {
      return dispatch_ollama(parse_body(req));
    });
    server.route("GET", "/api/integrations/openai/status", [this](const http::Request&) {
      return ok(openai_status());
    });
    server.route("POST", "/api/integrations/openai/dispatch", [this](const http::Request& req) {
      return dispatch_openai(parse_body(req));
    });
    server.route("GET", "/api/integrations/acp/status", [this](const http::Request&) {
      return ok(acp_status());
    });
    server.route("POST", "/api/integrations/acp/dispatch", [this](const http::Request& req) {
      return dispatch_acp(parse_body(req));
    });
    // The HealthKit bridge on a phone reaches these with server TLS and its
    // bearer token, not a client certificate: the PE's device ingest is a
    // user-facing surface under the runtime contract (RealityEngine_CI
    // docs/TRANSPORT_SECURITY.md; localHealthkitBridge docs/INGEST_CONTRACT.md).
    // Every other PE route, resync included (a service calls it), requires one.
    server.allow_without_client_certificate("/api/integrations/healthkit/ingest");
    server.allow_without_client_certificate("/api/integrations/healthkit/status");
    server.allow_without_client_certificate("/api/integrations/healthkit/scope");
    // Per source (owner, 2026-11-12; TRANSPORT_SECURITY.md): a source named in
    // HEALTHKIT_CLIENT_CERTIFICATE_REQUIRED (PIM's scope pushes) must present a
    // lane certificate on these routes too; the others keep server TLS and their token.
    server.route("GET", "/api/integrations/healthkit/status", [this](const http::Request& req) {
      auto q = req.queryParams.find("bridgeId");
      if (auto refused = device_certificate_refusal(req, q != req.queryParams.end() ? q->second : "")) return *refused;
      return ok(healthkit_status());
    });
    server.route("POST", "/api/integrations/healthkit/ingest", [this](const http::Request& req) {
      Json body = parse_body(req);
      if (auto refused = device_certificate_refusal(req, json_string_field(body, "bridgeId"))) return *refused;
      return ingest_healthkit(body, bearer_token(req));
    });
    server.route("POST", "/api/integrations/healthkit/scope", [this](const http::Request& req) {
      Json body = parse_body(req);
      std::string source = json_string_field(body, "source");
      if (source.empty()) source = json_string_field(body, "bridgeId");
      if (auto refused = device_certificate_refusal(req, source)) return *refused;
      return healthkit_scope(body, bearer_token(req));
    });
    server.route("POST", "/api/integrations/healthkit/resync", [this](const http::Request& req) {
      return healthkit_resync(parse_body(req), bearer_token(req));
    });
    server.route("GET", "/api/integrations/carekit/status", [this](const http::Request&) {
      return ok(carekit_status());
    });
    server.route("POST", "/api/integrations/carekit/ingest", [this](const http::Request& req) {
      return ingest_carekit(parse_body(req));
    });
    server.route("GET", "/api/integrations/status", [this](const http::Request&) {
      return ok(integration_status());
    });
    server.route("GET", "/.well-known/agent-card.json", [this](const http::Request& req) {
      std::string host;
      for (const auto& [k, v] : req.headers) {
        std::string lk = k;
        std::transform(lk.begin(), lk.end(), lk.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lk == "host") { host = v; break; }
      }
      const std::string baseUrl = host.empty() ? std::string{} : ("https://" + host);
      return ok(a2aService.agent_card(baseUrl));
    });
    server.route("POST", "/a2a", [this](const http::Request& req) {
      auto cb = [this](const std::string& dispatchId, const std::string& st) {
        (void)update_dispatch_record(dispatchId, Json::Object{{"status", st}});
      };
      auto commitCb = [this](const Json& values, const Json& ext, const reality::a2a::OriginAttribution& origin) {
        std::lock_guard<std::mutex> lock(stateMutex);
        (void)engine.register_a2a_ingress_source(values, ext, origin.originInstance, origin.foreignOrigin);
      };
      auto [status, body] = a2aService.handle_rpc(req.headers, parse_body(req), cb, {}, commitCb);
      return http::json_response(json::stringify(body), status);
    });
    server.route("GET", "/api/integrations/a2a/status", [this](const http::Request&) {
      return ok(a2aService.status_json());
    });
    server.route("GET", "/api/integrations/a2a/asks", [this](const http::Request& req) {
      auto q = req.queryParams.find("status");
      return ok(a2aService.list_asks(q != req.queryParams.end() ? q->second : ""));
    });
    server.route("POST", "/api/integrations/a2a/asks/:id", [this](const http::Request& req) {
      auto cb = [this](const std::string& dispatchId, const std::string& st) {
        (void)update_dispatch_record(dispatchId, Json::Object{{"status", st}});
      };
      auto [status, body] = a2aService.resolve_ask(req.pathParams.at("id"), parse_body(req), cb);
      return http::json_response(json::stringify(body), status);
    });
    server.route("POST", "/api/integrations/completions", [this](const http::Request& req) {
      return ingest_completion(parse_body(req));
    });
    server.route("GET", "/api/triggers/status", [this](const http::Request&) {
      return ok(trigger_status());
    });
    server.route("GET", "/api/dispatch/ledger", [this](const http::Request&) {
      return ok(dispatch_ledger());
    });
    server.route("GET", "/api/dispatch/records/:id", [this](const http::Request& req) {
      return read_dispatch_record(req.pathParams.at("id"));
    });
    server.route("PATCH", "/api/dispatch/records/:id", [this](const http::Request& req) {
      return update_dispatch_record(req.pathParams.at("id"), parse_body(req));
    });
    server.route("POST", "/api/dispatch/records/:id/replay", [this](const http::Request& req) {
      return replay_dispatch_record(req.pathParams.at("id"), parse_body(req));
    });
    server.route("POST", "/api/signals", [this](const http::Request& req) {
      return ingest_signal(parse_body(req));
    });
    // MQTT bridge status — connection state, bridge-level counters,
    // per-mapping counters.  Returns "enabled":false when the bridge is
    // not configured (env-driven; see MqttBridge::from_environment).
    server.route("GET", "/api/mqtt/status", [this](const http::Request&) {
      if (!mqttBridge) return ok(Json::Object{{"enabled", false}});
      auto clientStats = mqttBridge->client_stats();
      auto bridgeStats = mqttBridge->stats();
      const auto& cfg = mqttBridge->config();
      return ok(Json::Object{
        {"enabled",          true},
        {"connected",        mqttBridge->is_connected()},
        {"brokerHost",       cfg.brokerHost},
        {"brokerPort",       static_cast<double>(cfg.brokerPort)},
        {"clientId",         cfg.clientId},
        {"connectAttempts",  static_cast<double>(clientStats.connectAttempts)},
        {"connectSuccesses", static_cast<double>(clientStats.connectSuccesses)},
        {"messagesReceived", static_cast<double>(clientStats.messagesReceived)},
        {"bytesReceived",    static_cast<double>(clientStats.bytesReceived)},
        {"pingsSent",        static_cast<double>(clientStats.pingsSent)},
        {"reconnects",       static_cast<double>(clientStats.reconnects)},
        {"lastMessageAtMs",  static_cast<double>(clientStats.lastMessageAtMs)},
        {"bridge", Json::Object{
          {"messagesMapped",   static_cast<double>(bridgeStats.messagesMapped)},
          {"messagesRejected", static_cast<double>(bridgeStats.messagesRejected)},
          {"messagesUnmatched",static_cast<double>(bridgeStats.messagesUnmatched)},
          {"pushesTriggered",  static_cast<double>(bridgeStats.pushesTriggered)},
        }},
      });
    });
    // MQTT mapping registry — the loaded rules with per-mapping counters.
    // Surfaces the authority for how topics project into perceptual space
    // (per the design rule: mappings, not topic strings, encode RE offsets).
    server.route("GET", "/api/mqtt/mappings", [this](const http::Request&) {
      if (!mqttBridge) return ok(Json::Object{{"enabled", false}, {"mappings", Json::Array{}}});
      Json out = mqttBridge->registry().to_json();
      if (out.is_object()) out.object()["enabled"] = true;
      return ok(out);
    });
    // PUT /api/mqtt/mappings — hot-reload the mapping registry without
    // bouncing the broker connection.  Stops the existing bridge, constructs
    // a new one with the same client config + callbacks, and re-starts it.
    // Returns 409 if no broker config exists (PE was started without MQTT).
    server.route("PUT", "/api/mqtt/mappings", [this](const http::Request& req) {
      if (!mqttBridge)
        return http::error_response(
          "no broker config — set MQTT_BROKER_HOST at PE startup before reloading mappings", 409);
      auto body = parse_body(req);
      std::unique_ptr<mqtt::MappingRegistry> newRegistry;
      try {
        newRegistry = std::make_unique<mqtt::MappingRegistry>(mqtt::MappingRegistry::from_json(body));
      } catch (const std::exception& e) {
        return http::error_response(std::string("schema: ") + e.what(), 400);
      }
      if (newRegistry->size() == 0)
        return http::error_response(
          "mappings array is empty — at least one rule is required", 400);
      const char* overlapEnv = std::getenv("MQTT_ALLOW_REGION_OVERLAP");
      bool allowOverlap = overlapEnv &&
        (std::string(overlapEnv) == "1" || std::string(overlapEnv) == "true");
      auto warnings = newRegistry->validate_overlaps(allowOverlap);
      mqtt::ClientConfig cfg = mqttBridge->config();
      mqttBridge->stop();
      mqttBridge = std::make_unique<mqtt::MqttBridge>(
        cfg, std::move(newRegistry),
        [this](const std::string& sId, int off, int len, const Vector& vals, long ttl,
               const std::string& topic, const std::string& mId) {
          feed_mqtt_signal(sId, off, len, vals, ttl, topic, mId);
        },
        [this]() { do_push(false, true); });
      mqttBridge->start();
      declare_mqtt_sources(mqttBridge->registry());
      hub_broadcast(json::stringify(Json::Object{
        {"type", "mqtt-mappings-reloaded"},
        {"mappings", static_cast<double>(mqttBridge->registry().size())},
        {"timestamp", static_cast<double>(now_ms())},
      }));
      Json::Array warnArr;
      for (const auto& w : warnings) warnArr.push_back(w);
      return ok(Json::Object{
        {"success", true},
        {"enabled", true},
        {"mappings", static_cast<double>(mqttBridge->registry().size())},
        {"warnings", warnArr},
      });
    });
    // POST /api/mqtt/enable — accept brokerUrl + mappings registry, start bridge.
    // POST /api/mqtt/disable — stop bridge and clear it.
    server.route("POST", "/api/mqtt/enable", [this](const http::Request& req) {
      auto body = parse_body(req);
      // Parse mqtt://host:port or host:port
      std::string brokerUrl = body.at("brokerUrl").as_string("");
      if (brokerUrl.empty())
        return http::error_response("brokerUrl is required", 400);
      std::string addr = brokerUrl;
      auto schemeEnd = addr.find("://");
      if (schemeEnd != std::string::npos) addr = addr.substr(schemeEnd + 3);
      std::string brokerHost = addr;
      int brokerPort = 1883;
      auto colonPos = addr.rfind(':');
      if (colonPos != std::string::npos) {
        brokerHost = addr.substr(0, colonPos);
        try { brokerPort = std::stoi(addr.substr(colonPos + 1)); } catch (...) {}
      }
      // Parse mapping registry
      auto mappingsVal = body.at("mappings");
      std::unique_ptr<mqtt::MappingRegistry> newRegistry;
      try {
        newRegistry = std::make_unique<mqtt::MappingRegistry>(mqtt::MappingRegistry::from_json(mappingsVal));
      } catch (const std::exception& e) {
        return http::error_response(std::string("schema: ") + e.what(), 400);
      }
      if (newRegistry->size() == 0)
        return http::error_response("mappings array is empty — at least one rule is required", 400);
      const char* overlapEnv = std::getenv("MQTT_ALLOW_REGION_OVERLAP");
      bool allowOverlap = overlapEnv &&
        (std::string(overlapEnv) == "1" || std::string(overlapEnv) == "true");
      auto warnings = newRegistry->validate_overlaps(allowOverlap);
      // A running bridge's id, else this instance's MQTT_CLIENT_ID (#189).
      std::string clientId = mqtt::MqttBridge::enable_client_id(mqttBridge.get());
      if (mqttBridge) { mqttBridge->stop(); mqttBridge.reset(); }
      mqtt::ClientConfig cfg;
      cfg.brokerHost = brokerHost;
      cfg.brokerPort = brokerPort;
      cfg.clientId   = clientId;
      // Bug 5 fix: extract optional credentials from request body.
      std::string usernameVal = body.at("username").as_string("");
      std::string passwordVal = body.at("password").as_string("");
      if (!usernameVal.empty()) cfg.username = usernameVal;
      if (!passwordVal.empty()) cfg.password = passwordVal;
      try {
        mqttBridge = std::make_unique<mqtt::MqttBridge>(
          cfg, std::move(newRegistry),
          [this](const std::string& sId, int off, int len, const Vector& vals, long ttl,
                 const std::string& topic, const std::string& mId) {
            feed_mqtt_signal(sId, off, len, vals, ttl, topic, mId);
          },
          [this]() { do_push(false, true); });
        mqttBridge->start();
        declare_mqtt_sources(mqttBridge->registry());
        std::cerr << "MQTT bridge enabled via API — broker=" << brokerHost
                  << ":" << brokerPort << "\n";
      } catch (const std::exception& e) {
        mqttBridge.reset();
        return http::error_response(std::string("MQTT bridge failed to start: ") + e.what(), 500);
      }
      Json::Array warnArr;
      for (const auto& w : warnings) warnArr.push_back(w);
      return ok(Json::Object{
        {"success", true},
        {"enabled", true},
        {"mappings", static_cast<double>(mqttBridge->registry().size())},
        {"warnings", warnArr},
      });
    });
    server.route("POST", "/api/mqtt/disable", [this](const http::Request&) {
      if (mqttBridge) {
        mqttBridge->stop();
        mqttBridge.reset();
        std::cerr << "MQTT bridge disabled via API\n";
      }
      return ok(Json::Object{{"success", true}, {"enabled", false}});
    });

    server.route("POST", "/api/push", [this](const http::Request& req) {
      auto body = parse_body(req);
      bool includeMachineResults = body.at("includeMachineResults").as_bool(!body.at("compact").as_bool(false));
      bool async = body.at("async").as_bool(false);
      return do_push(includeMachineResults, async, body.at("only"));
    });
    server.route("GET", "/api/push/:id", [this](const http::Request& req) {
      return read_push_job(req.pathParams.at("id"));
    });
    server.route("POST", "/api/auto/start", [this](const http::Request& req) {
      auto body = parse_body(req);
      start_auto(static_cast<long>(body.at("intervalMs").as_number(1000)));
      return ok(Json::Object{{"success", true}, {"intervalMs", static_cast<double>(autoIntervalMs)}});
    });
    server.route("POST", "/api/auto/stop", [this](const http::Request&) {
      stop_auto();
      return ok(Json::Object{{"success", true}});
    });
    server.route("PATCH", "/api/config", [this](const http::Request& req) {
      auto body = parse_body(req);
      // The ISRE composition controls (RealityEngine_CI#603): validated before
      // anything changes, so a refused request changes nothing.
      const Json& capture = body.at("isreCapture");
      const Json& maxBytes = body.at("isreStoreMaxBytes");
      if (!capture.is_null() && !capture.is_bool())
        return http::error_response("isreCapture requires a boolean", 400);
      if (!maxBytes.is_null() && (!maxBytes.is_number() || maxBytes.as_number() < 0 ||
                                  maxBytes.as_number() > 9007199254740991.0 ||
                                  maxBytes.as_number() != std::floor(maxBytes.as_number())))
        return http::error_response("isreStoreMaxBytes requires a whole number in [0, 9007199254740991]", 400);
      // The frame starter (SURFACE_SPEC "Frame starter", #972): validated and
      // applied before anything else changes.
      if (!body.at("frameSelect").is_null()) {
        auto parsed = parse_frame_select(body.at("frameSelect"));
        if (!parsed) return http::error_response("frameSelect requires an array of {machine, sequence?}", 400);
        std::lock_guard<std::mutex> lock(starterMutex);
        frameSelect = std::move(*parsed);
      }
      if (!body.at("frameStarter").is_null() || !body.at("frameOracle").is_null()) {
        auto refused = set_frame_starter(body.at("frameStarter"), body.at("frameOracle"));
        if (refused) return http::error_response(refused->second, refused->first);
      }
      std::string algorithm;
      bool captureNow = false;
      long long bytesNow = 0;
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (body.at("matchAlgorithm").is_string()) engine.matchAlgorithm = match_algorithm_from_string(body.at("matchAlgorithm").as_string());
        algorithm = to_string(engine.matchAlgorithm);
        if (capture.is_bool()) {
          if (capture.as_bool() && !isreRecorder->taxonomy())
            return http::error_response("isreCapture requires re-source-kinds/" + std::to_string(isre::kTaxonomyVersion) +
                                        " in the corpus", 409);
          isreRecorder->controls().capture = capture.as_bool();
        }
        if (maxBytes.is_number()) {
          isreRecorder->controls().storeMaxBytes = static_cast<long long>(maxBytes.as_number());
          isreRecorder->refresh_budget();
        }
        captureNow = isreRecorder->controls().capture;
        bytesNow = isreRecorder->controls().storeMaxBytes;
      }
      broadcast_state();
      Json::Object answer{{"success", true}, {"matchAlgorithm", algorithm}, {"isreCapture", captureNow},
                          {"isreStoreMaxBytes", static_cast<double>(bytesNow)}};
      {
        std::lock_guard<std::mutex> lock(starterMutex);
        answer["frameStarter"] = frameStarter;
        answer["frameOracle"] = frameOracle.empty() ? Json(nullptr) : Json(frameOracle);
        answer["frameSelect"] = frame_select_json();
      }
      return ok(answer);
    });
    server.route("GET", "/api/frames/started", [this](const http::Request&) { return ok(frames_started_json()); });
    server.route("POST", "/api/frames/requests", [this](const http::Request& req) {
      auto body = parse_body(req);
      auto [status, answer] = frame_request(body);
      return http::json_response(json::stringify(answer), status);
    });
    // The PE half of K-lines (RealityEngine_CI#603; SURFACE_SPEC "Routes (PE)").
    server.route("GET", "/api/isre-composition/stats", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(stateMutex);
      return ok(isreRecorder->stats());
    });
    server.route("POST", "/api/isre-composition/export", [this](const http::Request& req) {
      Json body = parse_body(req);
      const long long from = body.at("from").is_number() ? static_cast<long long>(body.at("from").as_number()) : 0;
      const long long to = body.at("to").is_number() ? static_cast<long long>(body.at("to").as_number()) : -1;
      std::lock_guard<std::mutex> lock(stateMutex);
      http::Response r;
      r.status = 200;
      r.contentType = "application/x-ndjson";
      r.body = isreRecorder->export_bundle(from, to);
      return r;
    });
    server.route("GET", "/api/isre-composition", [this](const http::Request& req) {
      auto q = [&](const char* key) -> std::string {
        auto it = req.queryParams.find(key);
        return it == req.queryParams.end() ? std::string() : it->second;
      };
      auto whole = [](const std::string& raw, long long fallback) -> long long {
        if (raw.empty()) return fallback;
        if (!std::all_of(raw.begin(), raw.end(), [](unsigned char c) { return std::isdigit(c); })) return -2;
        try { return std::stoll(raw); } catch (...) { return -2; }
      };
      const long long from = whole(q("from"), 0), to = whole(q("to"), -1), limit = whole(q("limit"), 100);
      if (from < 0 || to < -1 || limit < 0)
        return http::error_response("from, to and limit are non-negative integers", 400);
      std::lock_guard<std::mutex> lock(stateMutex);
      return ok(isreRecorder->list(from, to, static_cast<int>(limit)));
    });
    server.route("POST", "/api/reset", [this](const http::Request& req) {
      // clearAudit — opt-in, default false (SURFACE_SPEC.md "Already-settled
      // instances", 2026-09-12; RealityEngine_CI#1025). Absent or false, the
      // dispatch and localAI invocation ledgers survive the reset. True clears
      // both so a caller (such as a live runtime trace) gets a clean floor.
      bool clearAudit = false;
      auto clearQuery = req.queryParams.find("clearAudit");
      if (clearQuery != req.queryParams.end()) {
        clearAudit = clearQuery->second == "true" || clearQuery->second == "1";
      } else if (!req.body.empty()) {
        try {
          const Json body = json::parse(req.body);
          const Json& flag = body.at("clearAudit");
          if (flag.is_bool()) {
            clearAudit = flag.as_bool();
          } else if (flag.is_string()) {
            const std::string& v = flag.as_string();
            clearAudit = (v == "true" || v == "1");
          }
        } catch (...) {
          // Malformed body or missing key does not refuse reset; clearAudit keeps default false.
        }
      }
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        engine.reset();
        lastPush = Json(nullptr);
      }
      if (clearAudit) {
        {
          std::lock_guard<std::mutex> lock(dispatchMutex);
          dispatchRecords.clear();
          dispatchRecordOrder.clear();
        }
        {
          std::lock_guard<std::mutex> lock(localAIInvocationMutex);
          localAIInvocations.clear();
        }
      }
      broadcast_state();
      return ok(Json::Object{{"success", true}, {"auditCleared", clearAudit}});
    });
    // Declaration is not read-triggered (RealityEngine_CPP#40,
    // RealityEngine_CI#163 point 2a). This route used to run
    // sync_test_sources_from_reality() first, which materialised one test
    // source per RE machine as a side effect of being asked what sources
    // existed — so the answer depended on when something last read rather than
    // on what had been registered:
    //
    //   * the runtime declared 807 sources at boot under
    //     --pe-source-bootstrap=off, where the flag means the corpus test
    //     integration never registered and the count is zero
    //   * a reset-then-arm sweep reported 1, 809, 639 and 544 sources needing
    //     activation across four structurally identical operations, because
    //     the sync ran between them at read time and overwrote what
    //     PerceptionEngine::reset() had just computed
    //
    // Membership changes on register/deregister only. The corpus test
    // integration registers at boot when PE_SOURCE_BOOTSTRAP says so, or
    // dynamically via POST /api/sources/bootstrap-from-machines.
    server.route("GET", "/api/sources", [this](const http::Request&) {
      Json::Array arr;
      std::lock_guard<std::mutex> lock(stateMutex);
      // One clock reading for the listing (RealityEngine_CI#175): the reported
      // `active` is stored AND validated, and every source in one payload is
      // validated against the same instant.
      const long long now = now_ms();
      for (const auto& s : engine.get_sources()) arr.push_back(to_json(s, now));
      return ok(Json::Object{{"sources", arr}});
    });
    server.route("POST", "/api/sources", [this](const http::Request& req) {
      SourceConfig src;
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        const Json body = parse_body(req);
        src = engine.add_source(source_from_json(body));
        // Reachable here too: source_from_json parses lastValue for sensors, so
        // a create that carries a live value derives active and drops the
        // caller's explicit false.
        if (asks_for_deactivation(body)) {
          engine.deactivate_source(src.id);
          auto paused = engine.get_source(src.id);
          if (paused) src = *paused;
        }
      }
      broadcast_state();
      return ok(Json::Object{{"source", to_json(src)}});
    });
    server.route("PATCH", "/api/sources/:id", [this](const http::Request& req) {
      SourceConfig added;
      bool reconciled = false;
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        auto existing = engine.get_source(req.pathParams.at("id"));
        if (!existing) return http::error_response("Source not found", 404);
        const Json body = parse_body(req);
        // Replaced in place, not removed and re-added: add_source keeps an
        // active source's activation instant across the patch, and removing it
        // first would make every PATCH a new activation and drop its
        // contention counters (ARBITER_CONTRACT.md §4.4b).
        if (body.is_object() && body.object().count("reconcileExpired")) {
          if (body.object().size() != 1 || !engine.reconcile_expired_source(existing->id, body.at("reconcileExpired")))
            return http::error_response("Source reconciliation precondition failed", 409);
          added = *engine.get_source(existing->id);
          reconciled = true;
        } else {
        auto updated = merge_source_patch(*existing, body);
        updated.id = req.pathParams.at("id");
        added = engine.add_source(updated);
        if (asks_for_deactivation(body)) {
          engine.deactivate_source(updated.id);
          auto paused = engine.get_source(updated.id);
          if (paused) added = *paused;
        }
        }
      }
      broadcast_state();
      Json::Object response{{"source", to_json(added)}};
      if (reconciled) response["reconciliation"] = Json::Object{{"version", 1}, {"scope", "SOURCE_REGION"}, {"cacheFence", true}, {"sensorWritesReplayed", 0}};
      return ok(response);
    });
    // STT contention (ARBITER_CONTRACT.md §4.4b): the contended cells of the
    // most recent push assembly and cumulative per-source counters.
    server.route("GET", "/api/sources/contention", [this](const http::Request&) {
      std::lock_guard<std::mutex> lock(stateMutex);
      return ok(engine.contention_json());
    });
    server.route("DELETE", "/api/sources/:id", [this](const http::Request& req) {
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!engine.remove_source(req.pathParams.at("id"))) return http::error_response("Source not found", 404);
      }
      broadcast_state();
      return ok(Json::Object{{"success", true}});
    });
    server.route("POST", "/api/sources/bootstrap-from-machines", [this](const http::Request&) {
      // Fetch /api/machines from RE and materialise one consolidated test source
      // per machine not already registered.  Delegates to the existing private
      // helper which holds stateMutex only for the duration of each individual
      // engine.add_source() call, so the HTTP fetch runs without the lock.
      BootstrapSummary summary = bootstrap_test_sources_from_reality();
      broadcast_state();
      return ok(summary.to_json());
    });
    server.route("POST", "/api/sensors/:sensorId", [this](const http::Request& req) {
      auto values = json::to_numbers(parse_body(req).at("values"));
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        found = engine.update_sensor_value(req.pathParams.at("sensorId"), values);
      }
      if (!found) return http::error_response("No sensor source with sensorId \"" + req.pathParams.at("sensorId") + "\"", 404);
      broadcast_state();
      return ok(Json::Object{{"success", true}, {"sensorId", req.pathParams.at("sensorId")}, {"timestamp", static_cast<double>(now_ms())}});
    });
    // The machine's `mutation` Source (SURFACE_SPEC "Re-deployment",
    // RealityEngine_CI#972). The body is the mutation, opaque to the PE: it is
    // handed to the RE to prepare, and the Source announces it at the next step.
    server.route("POST", "/api/machines/:id/mutation", [this](const http::Request& req) {
      const std::string seg = path_segment(url_decoded(req.pathParams.at("id")));
      // The RE names the machine (by id or name) and its notification cell,
      // without side effects, before anything is prepared.
      Json machine;
      try {
        machine = json::parse(http::get(realityEngineUrl + "/api/machines/" + seg + "/prepared"));
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 502);
      }
      if (!machine.at("machine").is_string()) return http::error_response("Machine not found", 404);
      const int cell = static_cast<int>(machine.at("notificationCell").as_number(-1));
      if (cell < 0) return http::error_response("machine declares no notification cell", 409);
      Json answer;
      try {
        answer = json::parse(http::post_json(realityEngineUrl + "/api/machines/" + seg + "/prepare", req.body));
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 502);
      }
      const std::string digest = answer.at("digest").as_string();
      if (digest.empty()) return http::json_response(json::stringify(answer), re_refusal_status(answer));
      const std::string name = machine.at("machine").as_string();
      std::string sourceId;
      {
        std::lock_guard<std::mutex> lock(mutationMutex);
        MutationSource& src = mutationSources[name];
        src.id = "mutation-" + kline::sha256_hex(name).substr(0, 16);
        src.machineId = machine.at("id").as_string();
        src.cell = cell;
        src.queue.push_back(digest);
        sourceId = src.id;
      }
      return http::json_response(json::stringify(Json::Object{{"success", true}, {"machine", name},
                                                              {"digest", digest}, {"source", sourceId}}), 202);
    });
    server.route("GET", "/api/machines", [this](const http::Request&) {
      try {
        // A plain pass-through to the RE. It used to declare a test source per
        // machine on the way through, and then to refresh the catalog copy;
        // neither is this route's business (RealityEngine_CI#163, #972).
        std::string raw = http::get(realityEngineUrl + "/api/machines");
        return http::json_response(raw);
      } catch (const std::exception& e) {
        return http::error_response(e.what(), 502);
      }
    });
  }

private:
  struct PushJob {
    std::string id;
    std::shared_ptr<std::promise<http::Response>> result;
    bool includeMachineResults = true;
    // Caller's subset selector, carried to the worker so an async push narrows
    // the same way a synchronous one does (RealityEngine_CI#367).
    Json only;
  };
  struct PushRecord {
    std::string id;
    std::string status = "queued";
    std::string body = "{}";
    long long createdAt = 0;
    long long updatedAt = 0;
  };
  struct DispatchRecord {
    std::string id;
    std::string envelopeId;
    std::string correlationId;
    std::string status = "recorded";
    std::string mode = "dry-run";
    std::string target;
    std::string machineId;
    // The CESs that folded into the merge operation this record came from. The
    // RE stopped emitting a scalar sequenceId when the fold moved into the
    // machine's atomic step, so a dispatch record names the set of Reality
    // Events behind the value rather than one arbitrarily chosen member
    // (FOLD_PLACEMENT.md 7).
    std::vector<std::string> sequenceIds;
    std::string ragStatusCode;
    std::string processStatus;
    std::string error;
    long long createdAt = 0;
    long long updatedAt = 0;
    int attempts = 0;
    Json providerReceipt = nullptr;
    Json envelope = Json::Object{};
    // Corpus OWL link {machineIri, sequenceIri, actionCode}, fields null when
    // the machine has no manifest entry (Machines SEMANTIC_AUDIT_CONTRACT.md M5).
    Json semantics = nullptr;
    // Id of the record this one replays; empty on a primary record.
    std::string replayOf;
    // The PE's clock when it stored the record, {instance, lamport}: a stored
    // message carries its clock in the body, because a header survives neither
    // storage nor forwarding (RealityEngine_CI#600). A completion names it as
    // causedBy.
    Json clock = nullptr;
  };
  struct TriggerDispatchSummary {
    int mergeOps = 0;
    int envelopesCreated = 0;
    int dispatchRecordsCreated = 0;
    int droppedNoGovernance = 0;
    int droppedNoDispatch = 0;
    int droppedCatalogCold = 0;
    int errors = 0;
  };
  struct DispatchBinding {
    std::string agent;
    std::string trigger;
    std::string action;
    std::string autonomyMode;
    Json::Array actions;
    Json writeBack = nullptr;
  };

  bool sensor_exists(const std::string& sensorId) const {
    for (const auto& s : engine.get_sources()) {
      if (s.kind == "sensor" && s.sensorId == sensorId) return true;
    }
    return false;
  }

  std::optional<SourceConfig> sensor_source_by_id(const std::string& sensorId) const {
    for (const auto& s : engine.get_sources()) {
      if (s.kind == "sensor" && s.sensorId == sensorId) return s;
    }
    return std::nullopt;
  }

  // Activation is earned; deactivation is not (#43). add_source derives a
  // sensor's stored flag from value liveness and ignores the flag the caller
  // asked for, which is right for activation — no caller may assert a sensor
  // into activity it has not earned. It also silently dropped an explicit
  // `"active": false`, leaving a live sensor with no way to be paused.
  //
  // Only the clear is honoured, so the invariant is untouched in the direction
  // that matters. Distinguishing "asked for false" from "field absent" needs
  // the body, not the merged SourceConfig, which is why this reads the JSON.
  static bool asks_for_deactivation(const Json& body) {
    return body.at("active").is_bool() && !body.at("active").as_bool(true);
  }

  static SourceConfig merge_source_patch(SourceConfig source, const Json& patch) {
    if (patch.at("name").is_string()) source.name = patch.at("name").as_string();
    if (patch.at("active").is_bool()) source.active = patch.at("active").as_bool();
    if (patch.at("region").is_object()) {
      source.region.offset = static_cast<int>(patch.at("region").at("offset").as_number(source.region.offset));
      source.region.length = static_cast<int>(patch.at("region").at("length").as_number(source.region.length));
    }
    if (source.kind == "test") {
      if (patch.at("loop").is_bool()) source.loop = patch.at("loop").as_bool();
    } else if (source.kind == "sensor") {
      if (patch.at("sensorId").is_string()) source.sensorId = patch.at("sensorId").as_string();
      if (patch.at("ttlMs").is_number()) source.ttlMs = static_cast<long>(patch.at("ttlMs").as_number());
    } else {
      if (patch.at("pattern").is_string()) source.pattern = sim_pattern_from_string(patch.at("pattern").as_string());
      if (patch.at("frequency").is_number()) source.frequency = patch.at("frequency").as_number();
      if (patch.at("amplitude").is_number()) source.amplitude = patch.at("amplitude").as_number();
      if (patch.at("dcOffset").is_number()) source.dcOffset = patch.at("dcOffset").as_number();
    }
    return source;
  }

  void start_auto(long intervalMs) {
    stop_auto();
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      autoIntervalMs = intervalMs > 0 ? intervalMs : 1000;
      autoRunning = true;
    }
    {
      std::lock_guard<std::mutex> lock(autoMutex);
      stopAutoWorker = false;
    }
    autoWorker = std::thread([this]() {
      while (true) {
        long interval = 1000;
        {
          std::lock_guard<std::mutex> lock(stateMutex);
          interval = autoIntervalMs;
        }
        std::unique_lock<std::mutex> lock(autoMutex);
        if (autoCv.wait_for(lock, std::chrono::milliseconds(interval), [this]() { return stopAutoWorker; })) return;
        lock.unlock();
        (void)do_push(true, false);
      }
    });
  }

  void stop_auto() {
    {
      std::lock_guard<std::mutex> lock(autoMutex);
      stopAutoWorker = true;
    }
    autoCv.notify_all();
    if (autoWorker.joinable()) autoWorker.join();
    std::lock_guard<std::mutex> lock(stateMutex);
    autoRunning = false;
  }

  std::set<std::string> existing_machine_names() const {
    std::set<std::string> names;
    try {
      Json data = json::parse(http::get(realityEngineUrl + "/api/machines"));
      for (const auto& m : data.at("machines").is_array() ? data.at("machines").array() : Json::Array{}) {
        names.insert(m.at("name").as_string());
      }
    } catch (...) {
    }
    return names;
  }

  size_t sync_test_sources_from_machine(const Json& machine) {
    std::string machineId = machine.at("id").as_string();
    if (machineId.empty()) return 0;
    const Json& mapping = machine.at("perceptualMapping");
    if (!mapping.is_object() || !mapping.at("input").is_object()) return 0;
    RegionMapping region{
      static_cast<int>(mapping.at("input").at("offset").as_number()),
      static_cast<int>(mapping.at("input").at("length").as_number())
    };
    const Json& sequences = machine.at("metadata").at("inputSequences");
    if (!sequences.is_array()) return 0;

    std::lock_guard<std::mutex> lock(stateMutex);
    // One source per machine — the machine encapsulates its test sequences
    // and stages them end-to-end inside a single source.  Concatenated
    // `inputs` plays sequence-1 to completion, then sequence-2, …, then
    // loops the entire set.  `segments` retains per-sequence boundaries
    // for UI display.
    const std::string id = test_source_id(machineId);
    // add_source() replaces by id, and the id derives from the machine, so a
    // reload overwrites in place rather than duplicating.
    if (sourceMergeOnly && engine.get_source(id)) return 0;

    SourceConfig source;
    source.kind = "test";
    source.id = id;
    source.machineId = machineId;
    source.machineName = machine.at("name").as_string(machineId);
    source.region = region;
    // Inactive by default. Activating every machine source made all three
    // runtimes replay their concatenated input sequences on every push, and the
    // divergence went three-way rather than away — event-1 agreed across all
    // three, events 2-5 differed between all three (RealityEngine_Scala#43).
    // PE_SOURCE_ACTIVATE_ON_LOAD=true turns it on for a deliberate experiment;
    // a corpus segment marked active still forces it below.
    source.active = sourceActivateOnLoad;
    source.loop = true;

    Json::Array segments;
    std::vector<std::string> segmentNames;
    for (size_t i = 0; i < sequences.array().size(); ++i) {
      const Json& seq = sequences.array()[i];
      if (!seq.at("events").is_array() || seq.at("events").array().empty()) continue;
      std::string segName = seq.at("name").as_string("Test sequence");
      segmentNames.push_back(segName);
      size_t beforeLen = source.inputs.size();
      for (const auto& vector : seq.at("events").array())
        source.inputs.push_back(json::to_numbers(vector));
      size_t segLen = source.inputs.size() - beforeLen;
      segments.push_back(Json::Object{
        {"name",   segName},
        {"length", static_cast<double>(segLen)},
      });
      if (seq.at("active").as_bool(false)) source.active = true;
    }
    if (source.inputs.empty()) return 0;

    if (segmentNames.size() == 1) {
      source.sequenceName = segmentNames.front();
      source.name = source.machineName + " / " + segmentNames.front();
    } else {
      std::ostringstream label;
      label << segmentNames.size() << " sequences";
      source.sequenceName = label.str();
      source.name = source.machineName + " / " + label.str();
    }
    source.sequenceMetadata = Json::Object{{"segments", Json(segments)}};
    source.testSequence = Json::Object{};

    // Leave an existing source alone unless the machine's definition actually
    // changed. This sync runs from do_push, so it executes on *every push*, and
    // add_source() replaces by id — which zeroes testStep and resets `active` to
    // sourceActivateOnLoad. Rebuilding unconditionally therefore destroyed
    // playback state on every push, and one line produced three defects that
    // looked unrelated:
    //
    //   * the interned sequence never advanced — the cursor was zeroed each
    //     push, so the source replayed its first vector forever while LSP and
    //     Scala walked theirs, and the trajectory comparison reported it as
    //     engine divergence (RealityEngine_CI corpus parity sweep, 2026-08-19)
    //   * PATCH /api/sources/:id {"active":…} answered 200 with the new value
    //     and then reported the old one, because the next push overwrote it
    //   * a source could not be held deactivated for the same reason
    //
    // The id derives from the machine, so it stayed stable throughout and made
    // the rebuild invisible to anything watching ids rather than state.
    //
    // Definition changes must still propagate, so the comparison is on what the
    // machine declares — region and the concatenated input vectors — rather than
    // on presence alone. A machine whose sequences were edited is rebuilt, and
    // resetting playback is correct in that case because the old cursor no
    // longer refers to the same sequence.
    if (auto existing = engine.get_source(id)) {
      if (sourceMergeOnly) return 0;
      if (existing->kind == "test"
          && existing->region.offset == source.region.offset
          && existing->region.length == source.region.length
          && existing->loop == source.loop
          && existing->inputs == source.inputs) {
        return 0;
      }
    }

    engine.add_source(source);
    return 1;
  }

  // Migration: prior bootstrap created one source per sequence.  Clear
  // any pre-existing per-machine source group so the consolidated source
  // above can replace it; runs once per bootstrap call.
  void consolidate_stale_test_sources() {
    std::lock_guard<std::mutex> lock(stateMutex);
    std::map<std::string, std::vector<std::string>> perMachine;
    for (const auto& s : engine.get_sources()) {
      if (s.kind != "test" || s.machineId.empty()) continue;
      perMachine[s.machineId].push_back(s.id);
    }
    for (const auto& [_mid, ids] : perMachine) {
      if (ids.size() > 1) for (const auto& id : ids) engine.remove_source(id);
    }
  }

  BootstrapSummary bootstrap_test_sources_from_machine_list(const Json& data) {
    consolidate_stale_test_sources();
    BootstrapSummary summary;
    for (const auto& machine : data.at("machines").is_array() ? data.at("machines").array() : Json::Array{}) {
      summary.machinesSeen++;
      size_t added = sync_test_sources_from_machine(machine);
      summary.created += added;
      if (added == 0) summary.skipped++;
    }
    return summary;
  }

  BootstrapSummary bootstrap_test_sources_from_reality() {
    try {
      return bootstrap_test_sources_from_machine_list(json::parse(http::get(realityEngineUrl + "/api/machines")));
    } catch (const std::exception& e) {
      BootstrapSummary summary;
      summary.errors.push_back(e.what());
      return summary;
    } catch (...) {
      BootstrapSummary summary;
      summary.errors.push_back("bootstrap failed");
      return summary;
    }
  }

  Json localai_status() const {
    Json health = nullptr;
    Json root = nullptr;
    bool reachable = false;
    try {
      root = json::parse(http::get(localAIBaseUrl + "/"));
      health = json::parse(http::get(localAIBaseUrl + "/health"));
      reachable = true;
    } catch (const std::exception& e) {
      health = Json::Object{{"error", e.what()}};
    }

    Json::Array sensors;
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      for (const auto& spec : localai_sensor_specs()) {
        sensors.push_back(Json::Object{
          {"sensorId", spec.sensorId},
          {"name", spec.name},
          {"region", to_json(spec.region)},
          {"registered", sensor_exists(spec.sensorId)},
        });
      }
    }

    return Json::Object{
      {"localAIBaseUrl", localAIBaseUrl},
      {"reachable", reachable},
      {"root", root},
      {"health", health},
      {"sensors", sensors},
      {"machineDirectory", localAIMachinesDirectory},
    };
  }

  Json localai_catalog() const {
    Json status = localai_status();
    Json graphSchema = nullptr;
    Json events = nullptr;
    try {
      graphSchema = json::parse(http::get(localAIBaseUrl + "/graph/schema"));
    } catch (const std::exception& e) {
      graphSchema = Json::Object{{"error", e.what()}};
    }
    try {
      events = json::parse(http::get(localAIBaseUrl + "/graphql/events"));
    } catch (const std::exception& e) {
      events = Json::Object{{"error", e.what()}};
    }

    // The allow-list is the configured policy, not a list kept here
    // (SURFACE_SPEC.md, localAI invoke contract; INTEGRATION_ROADMAP §6 Q7).
    std::string source;
    Json endpoints = localai_allowed_operations(&source);

    broadcast_state();
    return Json::Object{
      {"success", true},
      {"status", status},
      {"graphSchema", graphSchema},
      {"recentGraphQLEvents", events},
      {"invokeEndpoint", "/api/integrations/localai/invoke"},
      {"allowedEndpoints", endpoints},
      {"allowedEndpointsSource", source.empty() ? Json(nullptr) : Json(source)},
      {"realityBridge", Json::Object{
        {"sensors", Json::Array{
          "localai_rag_retrieval",
          "localai_rag_grading",
          "localai_agent_activity"
        }},
        {"bootstrapEndpoint", "/api/integrations/localai/bootstrap"},
        {"signalEndpoint", "/api/signals"}
      }}
    };
  }

  void load_integration_registry() {
    std::string path;
    if (const char* configured = std::getenv("INTEGRATIONS_CONFIG")) path = configured;
    if (path.empty() && fs::exists("config/integrations.json")) path = "config/integrations.json";
    if (path.empty()) return;

    std::lock_guard<std::mutex> lock(integrationMutex);
    integrationConfigPath = path;
    integrationRegistryLoaded = false;
    integrationRegistryError.clear();
    sourceMappingRegistry.clear();

    try {
      std::ifstream in(path);
      if (!in) throw std::runtime_error("unable to open integrations config: " + path);
      std::ostringstream buffer;
      buffer << in.rdbuf();
      integrationConfig = json::parse(buffer.str());
      const Json& mappings = integrationConfig.at("sourceMappings");
      if (mappings.is_array()) {
        for (const auto& mapping : mappings.array()) {
          std::string id = mapping.at("id").as_string();
          if (!id.empty()) sourceMappingRegistry[id] = mapping;
        }
      }
      const Json& integrations = integrationConfig.at("integrations");
      if (integrations.is_array()) {
        for (const auto& item : integrations.array()) {
          const std::string kind = item.at("kind").as_string();
          if (kind == "ollama") {
            if (item.at("baseUrl").is_string()) ollamaBaseUrl = item.at("baseUrl").as_string();
            if (item.at("model").is_string()) ollamaModel = item.at("model").as_string();
            if (item.at("completionSourceMappingId").is_string()) ollamaCompletionSourceMappingId = item.at("completionSourceMappingId").as_string();
          } else if (kind == "openai") {
            if (item.at("baseUrl").is_string()) openaiBaseUrl = item.at("baseUrl").as_string();
            if (item.at("model").is_string()) openaiModel = item.at("model").as_string();
            if (item.at("completionSourceMappingId").is_string()) openaiCompletionSourceMappingId = item.at("completionSourceMappingId").as_string();
          } else if (kind == "acp" || kind == "openclaw-acp") {
            acpEnabled = item.at("enabled").as_bool(acpEnabled);
            if (item.at("platform").is_string()) acpPlatform = item.at("platform").as_string();
            if (item.at("surface").is_string()) acpSurface = item.at("surface").as_string();
            if (item.at("command").is_string()) acpCommand = item.at("command").as_string();
            if (item.at("gatewayUrl").is_string()) acpGatewayUrl = item.at("gatewayUrl").as_string();
            if (item.at("sessionKey").is_string()) acpSessionKey = item.at("sessionKey").as_string();
            if (item.at("targetAgent").is_string()) acpTargetAgent = item.at("targetAgent").as_string();
            if (item.at("completionSourceMappingId").is_string()) acpCompletionSourceMappingId = item.at("completionSourceMappingId").as_string();
          } else if (kind == "healthkit") {
            if (item.at("bridgeId").is_string()) healthKitBridgeId = item.at("bridgeId").as_string();
            if (item.at("defaultSourceMappingId").is_string()) healthKitDefaultSourceMappingId = item.at("defaultSourceMappingId").as_string();
          } else if (kind == "carekit") {
            if (item.at("bridgeId").is_string()) careKitBridgeId = item.at("bridgeId").as_string();
            if (item.at("defaultSourceMappingId").is_string()) careKitDefaultSourceMappingId = item.at("defaultSourceMappingId").as_string();
          }
        }
      }
      integrationRegistryLoaded = true;
      std::cerr << "Integration registry loaded — path=" << path
                << " sourceMappings=" << sourceMappingRegistry.size() << "\n";
    } catch (const std::exception& e) {
      integrationConfig = Json::Object{};
      integrationRegistryError = e.what();
      std::cerr << "Integration registry failed to load: " << integrationRegistryError << "\n";
    }
  }

  void configure_ollama_from_environment() {
    if (const char* baseUrl = std::getenv("OLLAMA_BASE_URL")) ollamaBaseUrl = baseUrl;
    if (const char* model = std::getenv("OLLAMA_MODEL")) ollamaModel = model;
    if (const char* mapping = std::getenv("OLLAMA_COMPLETION_SOURCE_MAPPING_ID")) ollamaCompletionSourceMappingId = mapping;
    while (!ollamaBaseUrl.empty() && ollamaBaseUrl.back() == '/') ollamaBaseUrl.pop_back();
    if (const char* baseUrl = std::getenv("OPENAI_BASE_URL")) openaiBaseUrl = baseUrl;
    if (const char* model = std::getenv("OPENAI_MODEL")) openaiModel = model;
    if (const char* mapping = std::getenv("OPENAI_COMPLETION_SOURCE_MAPPING_ID")) openaiCompletionSourceMappingId = mapping;
    if (const char* apiKey = std::getenv("OPENAI_API_KEY")) openaiApiKey = apiKey;
    while (!openaiBaseUrl.empty() && openaiBaseUrl.back() == '/') openaiBaseUrl.pop_back();
    if (openaiBaseUrl.empty()) openaiBaseUrl = ollamaBaseUrl + "/v1";
    if (const char* enabled = std::getenv("ACP_ENABLED")) acpEnabled = truthy_env(enabled);
    if (const char* platform = std::getenv("ACP_PLATFORM")) acpPlatform = platform;
    if (const char* surface = std::getenv("ACP_SURFACE")) acpSurface = surface;
    if (const char* command = std::getenv("ACP_COMMAND")) acpCommand = command;
    if (const char* command = std::getenv("OPENCLAW_ACP_COMMAND")) acpCommand = command;
    if (const char* url = std::getenv("ACP_GATEWAY_URL")) acpGatewayUrl = url;
    if (const char* url = std::getenv("OPENCLAW_GATEWAY_URL")) acpGatewayUrl = url;
    if (const char* session = std::getenv("ACP_SESSION_KEY")) acpSessionKey = session;
    if (const char* session = std::getenv("OPENCLAW_ACP_SESSION")) acpSessionKey = session;
    if (const char* agent = std::getenv("ACP_TARGET_AGENT")) acpTargetAgent = agent;
    if (const char* mapping = std::getenv("ACP_COMPLETION_SOURCE_MAPPING_ID")) acpCompletionSourceMappingId = mapping;
    if (const char* bridgeId = std::getenv("HEALTHKIT_BRIDGE_ID")) healthKitBridgeId = bridgeId;
    if (const char* mapping = std::getenv("HEALTHKIT_DEFAULT_SOURCE_MAPPING_ID")) healthKitDefaultSourceMappingId = mapping;
    if (const char* token = std::getenv("HEALTHKIT_BRIDGE_TOKEN")) healthKitBridgeToken = token;
    if (const char* list = std::getenv("HEALTHKIT_CLIENT_CERTIFICATE_REQUIRED")) {
      std::string all = list, item;
      for (std::size_t i = 0; i <= all.size(); ++i) {
        if (i == all.size() || all[i] == ',') {
          item.erase(0, item.find_first_not_of(" \t"));
          item.erase(item.find_last_not_of(" \t") + 1);
          if (!item.empty()) healthKitCertificateSources.insert(item);
          item.clear();
        } else {
          item += all[i];
        }
      }
    }
    if (const char* bridgeId = std::getenv("CAREKIT_BRIDGE_ID")) careKitBridgeId = bridgeId;
    if (const char* mapping = std::getenv("CAREKIT_DEFAULT_SOURCE_MAPPING_ID")) careKitDefaultSourceMappingId = mapping;
    if (const char* token = std::getenv("CAREKIT_BRIDGE_TOKEN")) careKitBridgeToken = token;
  }

  // A device route's source must present a client certificate when it is listed
  // in HEALTHKIT_CLIENT_CERTIFICATE_REQUIRED; with none named, the source is the
  // configured bridge. Only on TLS: plaintext has no certificates to ask for.
  std::optional<http::Response> device_certificate_refusal(const http::Request& req, const std::string& named) const {
    const std::string& source = named.empty() ? healthKitBridgeId : named;
    if (req.tls && !req.clientCertificate && healthKitCertificateSources.count(source))
      return http::error_response("client certificate required", 403);
    return std::nullopt;
  }

  static std::string json_string_field(const Json& body, const std::string& key) {
    return body.at(key).as_string();  // "" when absent or not a string
  }

  Json configured_source_mapping(const std::string& id) const {
    std::lock_guard<std::mutex> lock(integrationMutex);
    auto it = sourceMappingRegistry.find(id);
    return it == sourceMappingRegistry.end() ? Json(nullptr) : it->second;
  }

  Json integration_status() const {
    std::lock_guard<std::mutex> lock(integrationMutex);
    Json::Array integrations;
    const Json& configuredIntegrations = integrationConfig.at("integrations");
    if (configuredIntegrations.is_array()) {
      for (const auto& item : configuredIntegrations.array()) {
        integrations.push_back(Json::Object{
          {"id", item.at("id").as_string()},
          {"kind", item.at("kind").as_string()},
          {"enabled", item.at("enabled").as_bool(false)}
        });
      }
    }
    Json::Array sourceMappings;
    for (const auto& [id, mapping] : sourceMappingRegistry) {
      sourceMappings.push_back(Json::Object{
        {"id", id},
        {"sensorId", mapping.at("sensorId").as_string()},
        {"sensorIdTemplate", mapping.at("sensorIdTemplate").as_string()},
        {"region", mapping.at("region").is_object() ? mapping.at("region") : Json(nullptr)},
        {"ttlMs", mapping.at("ttlMs").is_number() ? mapping.at("ttlMs") : Json(nullptr)}
      });
    }
    return Json::Object{
      {"loaded", integrationRegistryLoaded},
      {"path", integrationConfigPath.empty() ? Json(nullptr) : Json(integrationConfigPath)},
      {"error", integrationRegistryError.empty() ? Json(nullptr) : Json(integrationRegistryError)},
      {"integrationCount", static_cast<double>(integrations.size())},
      {"sourceMappingCount", static_cast<double>(sourceMappingRegistry.size())},
      {"integrations", integrations},
      {"sourceMappings", sourceMappings},
      {"completionEndpoint", "/api/integrations/completions"},
      {"ollama", Json::Object{
        {"baseUrl", ollamaBaseUrl},
        {"model", ollamaModel},
        {"completionSourceMappingId", ollamaCompletionSourceMappingId},
        {"statusEndpoint", "/api/integrations/ollama/status"},
        {"dispatchEndpoint", "/api/integrations/ollama/dispatch"}
      }},
      {"openai", Json::Object{
        {"baseUrl", openaiBaseUrl},
        {"model", openaiModel},
        {"hasApiKey", !openaiApiKey.empty()},
        {"completionSourceMappingId", openaiCompletionSourceMappingId},
        {"statusEndpoint", "/api/integrations/openai/status"},
        {"dispatchEndpoint", "/api/integrations/openai/dispatch"}
      }},
      {"acp", acp_status()},
      {"healthkit", Json::Object{
        {"bridgeId", healthKitBridgeId},
        {"tokenConfigured", !healthKitBridgeToken.empty()},
        {"registryKey", "healthkit:<typeIdentifier>"},
        {"statusEndpoint", "/api/integrations/healthkit/status"},
        {"ingestEndpoint", "/api/integrations/healthkit/ingest"}
      }},
      {"carekit", Json::Object{
        {"bridgeId", careKitBridgeId},
        {"defaultSourceMappingId", careKitDefaultSourceMappingId},
        {"tokenConfigured", !careKitBridgeToken.empty()},
        {"statusEndpoint", "/api/integrations/carekit/status"},
        {"ingestEndpoint", "/api/integrations/carekit/ingest"}
      }}
    };
  }

  Json healthkit_status() const {
    return Json::Object{
      {"bridgeId", healthKitBridgeId},
      {"enabled", true},
      {"tokenConfigured", !healthKitBridgeToken.empty()},
      {"nativeAppRequired", true},
      {"nativeWorkOutsideRepo", true},
      {"registryKey", "healthkit:<typeIdentifier>"},
      {"statusEndpoint", "/api/integrations/healthkit/status"},
      {"ingestEndpoint", "/api/integrations/healthkit/ingest"},
      {"contract", Json::Object{
        {"transport", "https"},
        {"singleSample", Json::Array{"type", "value", "sourceName"}},
        {"batchSamples", Json::Array{"bridgeId", "samples[]"}},
        {"auth", healthKitBridgeToken.empty() ? "none" : "bridgeToken|bearer"}
      }},
      {"scope", healthkit_scope_json(healthKitBridgeId)}
    };
  }

  // ── HealthKit scope and resync (localHealthkitBridge INGEST_CONTRACT.md,
  // "Scope and resync") ──────────────────────────────────────────────────
  // The data scope -- which HealthKit types flow -- changes through an
  // authorization workflow tied to the owner's Solid pod. The PE is the scope
  // authority. A bridge is open until its first scope message; from then on
  // only active types are ingested. Resync runs the other way: a consumer asks,
  // through the PE, for the producer to re-send.
  struct HkBridgeScope {
    bool declared = false;
    long long generation = 0;
    std::map<std::string, Json> types;                         // type -> {state, source, updatedAt}
    std::map<std::string, std::set<std::string>> sensorsByType; // type -> sensorIds it wrote
    std::deque<Json> resyncRequests;
  };
  mutable std::mutex hkScopeMutex;
  std::map<std::string, HkBridgeScope> hkScopes;

  bool healthkit_authorized(const Json& body, const std::string& bearerToken) const {
    const std::string t = body.at("bridgeToken").as_string(body.at("token").as_string());
    return healthKitBridgeToken.empty() || t == healthKitBridgeToken || bearerToken == healthKitBridgeToken;
  }

  Json healthkit_scope_json(const std::string& bridgeId) const {
    std::lock_guard<std::mutex> lock(hkScopeMutex);
    Json::Object types;
    Json::Array requests;
    bool declared = false;
    long long generation = 0;
    auto it = hkScopes.find(bridgeId);
    if (it != hkScopes.end()) {
      declared = it->second.declared;
      generation = it->second.generation;
      for (const auto& [t, st] : it->second.types) types[t] = st;
      for (const auto& r : it->second.resyncRequests) requests.push_back(r);
    }
    return Json::Object{{"declared", declared}, {"generation", static_cast<double>(generation)},
                        {"types", Json(types)}, {"resyncRequests", Json(requests)}};
  }

  // "" when the type may be ingested, otherwise the refusal reason.
  std::string healthkit_scope_refusal(const std::string& bridgeId, const std::string& type) const {
    std::lock_guard<std::mutex> lock(hkScopeMutex);
    auto it = hkScopes.find(bridgeId);
    if (it == hkScopes.end() || !it->second.declared) return "";
    auto t = it->second.types.find(type);
    if (t == it->second.types.end()) return "not-in-scope";
    const std::string state = t->second.at("state").as_string();
    if (state == "active") return "";
    return state == "locked" ? "locked" : "not-in-scope";
  }

  http::Response healthkit_scope(const Json& body, const std::string& bearerToken) {
    if (!body.is_object()) return http::error_response("HealthKit scope body must be a JSON object", 400);
    if (!healthkit_authorized(body, bearerToken)) return http::error_response("HealthKit bridge token rejected", 401);
    const std::string bridgeId = body.at("bridgeId").as_string(healthKitBridgeId);
    const std::string action = body.at("action").as_string();
    static const std::map<std::string, std::string> kState{{"add", "active"}, {"lock", "locked"}, {"remove", "removed"}};
    auto target = kState.find(action);
    if (target == kState.end()) return http::error_response("scope action must be add, lock or remove", 400);
    std::vector<std::string> types = json::to_strings(body.at("types"));
    if (types.empty()) return http::error_response("scope requires a non-empty types array", 400);
    const std::string source = body.at("source").as_string();
    const long long now = now_ms();

    Json::Array applied;
    std::vector<std::string> sensorsToRemove;
    long long generation = 0;
    {
      std::lock_guard<std::mutex> lock(hkScopeMutex);
      HkBridgeScope& scope = hkScopes[bridgeId];
      scope.declared = true;
      for (const auto& type : types) {
        auto prev = scope.types.find(type);
        Json previous = prev == scope.types.end() ? Json(nullptr) : prev->second.at("state");
        scope.types[type] = Json::Object{{"state", target->second},
                                         {"source", source.empty() ? Json(nullptr) : Json(source)},
                                         {"updatedAt", static_cast<double>(now)}};
        if (action == "remove") {
          for (const auto& sid : scope.sensorsByType[type]) sensorsToRemove.push_back(sid);
          scope.sensorsByType.erase(type);
        }
        applied.push_back(Json::Object{{"type", type}, {"state", target->second}, {"previous", previous}});
      }
      generation = ++scope.generation;
    }
    // Removed means absent, not zero: the type's sources leave the PE.
    for (const auto& sid : sensorsToRemove) {
      if (auto src = sensor_source_by_id(sid)) engine.remove_source(src->id);
    }
    Json::Array typeArr;
    for (const auto& t : types) typeArr.push_back(t);
    hub_broadcast(json::stringify(Json::Object{
      {"type", "healthkit.scope.changed"}, {"bridgeId", bridgeId}, {"action", action},
      {"types", Json(typeArr)}, {"generation", static_cast<double>(generation)}}));
    return ok(Json::Object{{"success", true}, {"bridgeId", bridgeId}, {"action", action},
                           {"generation", static_cast<double>(generation)}, {"applied", Json(applied)}});
  }

  http::Response healthkit_resync(const Json& body, const std::string& bearerToken) {
    if (!body.is_object()) return http::error_response("HealthKit resync body must be a JSON object", 400);
    if (!healthkit_authorized(body, bearerToken)) return http::error_response("HealthKit bridge token rejected", 401);
    const std::string bridgeId = body.at("bridgeId").as_string(healthKitBridgeId);
    const std::string requestedBy = body.at("requestedBy").as_string();
    if (requestedBy.empty()) return http::error_response("resync requires requestedBy", 400);
    std::vector<std::string> requested = json::to_strings(body.at("types"));

    std::lock_guard<std::mutex> lock(hkScopeMutex);
    HkBridgeScope& scope = hkScopes[bridgeId];
    if (requested.empty()) {
      // Every type in scope; under open scope, every type seen from this bridge.
      if (scope.declared) {
        for (const auto& [t, st] : scope.types) if (st.at("state").as_string() == "active") requested.push_back(t);
      } else {
        for (const auto& [t, sensors] : scope.sensorsByType) requested.push_back(t);
      }
    }
    Json::Array accepted, refused;
    for (const auto& type : requested) {
      std::string reason;
      if (scope.declared) {
        auto t = scope.types.find(type);
        if (t == scope.types.end()) reason = "not-in-scope";
        else if (t->second.at("state").as_string() == "locked") reason = "locked";
        else if (t->second.at("state").as_string() != "active") reason = "not-in-scope";
      }
      if (reason.empty()) accepted.push_back(type);
      else refused.push_back(Json::Object{{"type", type}, {"reason", reason}});
    }
    Json request = Json::Object{
      {"id", make_id("hk-resync")}, {"bridgeId", bridgeId}, {"types", Json(accepted)},
      {"requestedBy", requestedBy}, {"requestedAt", static_cast<double>(now_ms())},
      {"state", "pending"}, {"fulfilledAt", Json(nullptr)}};
    if (accepted.empty()) {
      return http::json_response(json::stringify(Json::Object{
        {"success", false}, {"request", Json(nullptr)}, {"refused", Json(refused)}}), 409);
    }
    scope.resyncRequests.push_back(request);
    while (scope.resyncRequests.size() > 32) scope.resyncRequests.pop_front();
    return http::json_response(json::stringify(Json::Object{
      {"success", true}, {"request", request}, {"refused", Json(refused)}}), 202);
  }

  Json carekit_status() const {
    return Json::Object{
      {"bridgeId", careKitBridgeId},
      {"enabled", true},
      {"defaultSourceMappingId", careKitDefaultSourceMappingId},
      {"tokenConfigured", !careKitBridgeToken.empty()},
      {"nativeAppRequired", true},
      {"nativeWorkOutsideRepo", true},
      {"registryKey", "carekit:<sampleType>"},
      {"statusEndpoint", "/api/integrations/carekit/status"},
      {"ingestEndpoint", "/api/integrations/carekit/ingest"},
      {"contract", Json::Object{
        {"transport", "https"},
        {"singleSample", Json::Array{"bridgeId", "sampleType", "sourceMappingId", "values"}},
        {"batchSamples", Json::Array{"bridgeId", "samples[]"}},
        {"auth", careKitBridgeToken.empty() ? "external-transport" : "bridgeToken"}
      }}
    };
  }

  Json ollama_status() const {
    Json tags = nullptr;
    Json error = nullptr;
    bool reachable = false;
    try {
      tags = json::parse(http::get(ollamaBaseUrl + "/api/tags"));
      reachable = true;
    } catch (const std::exception& e) {
      error = Json(e.what());
    }
    return Json::Object{
      {"baseUrl", ollamaBaseUrl},
      {"model", ollamaModel},
      {"completionSourceMappingId", ollamaCompletionSourceMappingId},
      {"reachable", reachable},
      {"tags", tags},
      {"error", error},
      {"dispatchEndpoint", "/api/integrations/ollama/dispatch"}
    };
  }

  Json openai_status() const {
    Json models = nullptr;
    Json error = nullptr;
    bool reachable = false;
    // The key is optional (RealityEngine_CI#692): ask the endpoint either way.
    try {
      models = json::parse(http::request_json("GET", openaiBaseUrl + "/models", "", openai_headers()));
      reachable = !models.at("error").is_object();
      if (!reachable) error = models.at("error");
    } catch (const std::exception& e) {
      error = Json(e.what());
    }
    return Json::Object{
      {"baseUrl", openaiBaseUrl},
      {"model", openaiModel},
      {"hasApiKey", !openaiApiKey.empty()},
      {"completionSourceMappingId", openaiCompletionSourceMappingId},
      {"reachable", reachable},
      {"models", models},
      {"error", error},
      {"dispatchEndpoint", "/api/integrations/openai/dispatch"}
    };
  }

  Json acp_status() const {
    return Json::Object{
      {"enabled", acpEnabled},
      {"platform", acpPlatform},
      {"surface", acpSurface},
      {"adapter", "openclaw-xacp"},
      {"command", acpCommand},
      {"gatewayUrl", acpGatewayUrl.empty() ? Json(nullptr) : Json(acpGatewayUrl)},
      {"sessionKey", acpSessionKey.empty() ? Json(nullptr) : Json(acpSessionKey)},
      {"targetAgent", acpTargetAgent},
      {"completionSourceMappingId", acpCompletionSourceMappingId},
      {"dispatchEndpoint", "/api/integrations/acp/dispatch"},
      {"completionEndpoint", "/api/integrations/completions"},
      {"noWaitDispatch", true},
      {"contract", Json::Object{
        {"dispatch", "Record an ACP/OpenClaw handoff receipt only; do not run or wait for the harness in the PE cycle."},
        {"completion", "External ACP/OpenClaw adapters commit finished results through /api/integrations/completions."}
      }}
    };
  }

  // Shape settled 3-of-3 in SURFACE_SPEC.md, "Dispatch surface shapes".
  Json trigger_status() const {
    // The machineCatalog* keys keep their names and report the on-demand
    // binding cache (SURFACE_SPEC "Trigger status", #972).
    long long catalogRefreshedAt = 0;
    size_t catalogSize = 0;
    {
      std::lock_guard<std::mutex> lock(bindingCacheMutex);
      catalogRefreshedAt = bindingCacheFilledAt;
      catalogSize = bindingCache.size();
    }
    std::lock_guard<std::mutex> lock(dispatchMutex);
    return Json::Object{
      {"participation", std::string(triggerDispatchEnabled ? "active" : "not-active")},
      {"enabled", triggerDispatchEnabled},
      {"mode", triggerDispatchMode},
      {"graphqlEndpoint", triggerGraphQLEndpoint},
      {"records", static_cast<double>(dispatchRecords.size())},
      {"envelopesCreated", static_cast<double>(triggerEnvelopesCreated)},
      {"droppedNoGovernance", static_cast<double>(triggerDroppedNoGovernance)},
      {"droppedNoDispatch", static_cast<double>(triggerDroppedNoDispatch)},
      {"droppedCatalogCold", static_cast<double>(triggerDroppedCatalogCold)},
      {"replaysCreated", static_cast<double>(triggerReplaysCreated)},
      {"dispatchErrors", static_cast<double>(triggerDispatchErrors)},
      {"machineCatalogCold", catalogRefreshedAt == 0},
      {"machineCatalogRefreshedAt", static_cast<double>(catalogRefreshedAt)},
      {"machineCatalogSize", static_cast<double>(catalogSize)}
    };
  }

  Json dispatch_record_json(const DispatchRecord& r) const {
    Json::Object out{
      {"id", r.id},
      {"envelopeId", r.envelopeId},
      {"correlationId", r.correlationId},
      {"status", r.status},
      {"mode", r.mode},
      {"target", r.target},
      {"machineId", r.machineId},
      {"sequenceIds", json::strings(r.sequenceIds)},
      {"ragStatusCode", r.ragStatusCode.empty() ? Json(nullptr) : Json(r.ragStatusCode)},
      {"processStatus", r.processStatus.empty() ? Json(nullptr) : Json(r.processStatus)},
      {"attempts", static_cast<double>(r.attempts)},
      {"createdAt", static_cast<double>(r.createdAt)},
      {"updatedAt", static_cast<double>(r.updatedAt)},
      {"providerReceipt", r.providerReceipt.is_null() ? Json(nullptr) : r.providerReceipt},
      {"envelope", r.envelope},
      // Always present, null when empty: the record's key set is part of the
      // 3-of-3 contract, and an optional key makes it vary record to record.
      {"error", r.error.empty() ? Json(nullptr) : Json(r.error)},
      {"semantics", r.semantics.is_object() ? r.semantics : dispatch_semantics_unjoined()},
      {"replayOf", r.replayOf.empty() ? Json(nullptr) : Json(r.replayOf)},
      {"clock", r.clock}
    };
    return out;
  }

  Json dispatch_ledger() const {
    Json::Array arr;
    std::lock_guard<std::mutex> lock(dispatchMutex);
    for (const auto& id : dispatchRecordOrder) {
      auto it = dispatchRecords.find(id);
      if (it != dispatchRecords.end()) arr.push_back(dispatch_record_json(it->second));
    }
    return Json::Object{
      {"enabled", triggerDispatchEnabled},
      {"mode", triggerDispatchMode},
      {"records", arr}
    };
  }

  http::Response read_dispatch_record(const std::string& id) const {
    std::lock_guard<std::mutex> lock(dispatchMutex);
    auto it = dispatchRecords.find(id);
    if (it == dispatchRecords.end()) return http::error_response("Dispatch record not found", 404);
    return ok(Json::Object{{"record", dispatch_record_json(it->second)}});
  }

  std::optional<DispatchRecord> dispatch_record_snapshot(const std::string& id) const {
    std::lock_guard<std::mutex> lock(dispatchMutex);
    auto it = dispatchRecords.find(id);
    if (it == dispatchRecords.end()) return std::nullopt;
    return it->second;
  }

  http::Response update_dispatch_record(const std::string& id, const Json& body) {
    if (!body.is_object()) return http::error_response("dispatch update body must be a JSON object", 400);
    DispatchRecord updated;
    {
      std::lock_guard<std::mutex> lock(dispatchMutex);
      auto it = dispatchRecords.find(id);
      if (it == dispatchRecords.end()) return http::error_response("Dispatch record not found", 404);

      DispatchRecord& record = it->second;
      if (body.at("status").is_string()) record.status = body.at("status").as_string();
      if (body.at("error").is_string()) record.error = body.at("error").as_string();
      if (body.at("clearError").as_bool(false)) record.error.clear();
      if (body.at("attempts").is_number()) record.attempts = static_cast<int>(body.at("attempts").as_number());
      else if (body.at("incrementAttempts").as_bool(false)) ++record.attempts;

      Json receipt = record.providerReceipt.is_object() ? record.providerReceipt : Json::Object{};
      if (body.at("providerReceipt").is_object()) receipt = merge_objects(receipt, body.at("providerReceipt"));
      if (body.at("provider").is_string()) receipt.object()["provider"] = body.at("provider").as_string();
      if (body.at("adapter").is_string()) receipt.object()["adapter"] = body.at("adapter").as_string();
      if (body.at("externalRunId").is_string()) receipt.object()["externalRunId"] = body.at("externalRunId").as_string();
      if (!receipt.object().empty()) record.providerReceipt = receipt;

      record.updatedAt = now_ms();
      updated = record;
    }

    hub_broadcast(json::stringify(Json::Object{
      {"type", "dispatch.record.updated"},
      {"dispatchId", updated.id},
      {"status", updated.status},
      {"target", updated.target},
      {"attempts", static_cast<double>(updated.attempts)},
      {"timestamp", static_cast<double>(updated.updatedAt)}
    }));

    return ok(Json::Object{
      {"success", true},
      {"record", dispatch_record_json(updated)}
    });
  }

  // POST /api/dispatch/records/:id/replay -- settled 3-of-3 (SURFACE_SPEC.md,
  // "Dispatch replay"; INTEGRATION_ROADMAP §6 Q6, RealityEngine_CI#100). A new
  // record re-emitting the original's envelope: mode "replay", replayOf set,
  // delivery state reset, no provider called, no PE/RE state touched. With
  // {"freshIds": true} the envelope and correlation ids are re-minted (in the
  // envelope too); otherwise the replay keeps the original's causal chain.
  http::Response replay_dispatch_record(const std::string& id, const Json& body) {
    const bool freshIds = body.is_object() && body.at("freshIds").as_bool(false);
    DispatchRecord replay;
    {
      std::lock_guard<std::mutex> lock(dispatchMutex);
      auto it = dispatchRecords.find(id);
      if (it == dispatchRecords.end()) return http::error_response("Dispatch record not found", 404);
      const DispatchRecord& original = it->second;
      const long long now = now_ms();
      replay = original;
      replay.id = make_id("dispatch");
      replay.status = "recorded";
      replay.mode = "replay";
      replay.attempts = 0;
      replay.providerReceipt = nullptr;
      replay.error.clear();
      replay.replayOf = original.id;
      replay.clock = event_clock_json(participantClock, participantClock.send());
      replay.createdAt = now;
      replay.updatedAt = now;
      if (freshIds) {
        replay.envelopeId = make_id("trigger-envelope");
        replay.correlationId = make_id("trigger-correlation");
        if (replay.envelope.is_object()) {
          replay.envelope.object()["envelopeId"] = replay.envelopeId;
          replay.envelope.object()["correlationId"] = replay.correlationId;
          replay.envelope.object()["emittedAtMs"] = static_cast<double>(now);
        }
      }
      dispatchRecords[replay.id] = replay;
      dispatchRecordOrder.push_back(replay.id);
      ++triggerEnvelopesCreated;
      ++triggerReplaysCreated;
      trim_dispatch_records();
    }
    hub_broadcast(json::stringify(Json::Object{
      {"type", "trigger.envelope.created"},
      {"envelopeId", replay.envelopeId},
      {"correlationId", replay.correlationId},
      {"dispatchId", replay.id},
      {"target", replay.target},
      {"mode", replay.mode},
      {"replayOf", replay.replayOf}
    }));
    return ok(Json::Object{
      {"success", true},
      {"record", dispatch_record_json(replay)},
      {"replayOf", id},
      {"freshIds", freshIds}
    });
  }

  Json localai_ledger() const {
    std::lock_guard<std::mutex> lock(localAIInvocationMutex);
    return Json::Object{
      {"provider", std::string("localai")},
      {"endpoint", localAIBaseUrl},
      {"records", localAIInvocations}
    };
  }

  // Append one invocation record. Called on both the success and the failure
  // path: a call that failed is still a call that was made, and a ledger that
  // only records successes cannot answer "was this attempted".
  void record_localai_invocation(Json record) const {
    std::lock_guard<std::mutex> lock(localAIInvocationMutex);
    localAIInvocations.push_back(std::move(record));
    while (localAIInvocations.size() > localAIInvocationCapacity) {
      localAIInvocations.erase(localAIInvocations.begin());
    }
  }

  http::Response invoke_localai(const Json& body) const {
    std::string endpoint;
    if (body.at("endpoint").is_string()) endpoint = body.at("endpoint").as_string();
    else if (body.at("path").is_string()) endpoint = body.at("path").as_string();
    else return http::json_response(json::stringify(Json::Object{
        {"success", false}, {"error", std::string("localAI invocation requires endpoint or path")}}), 400);
    if (endpoint.empty() || endpoint[0] != '/') endpoint = "/" + endpoint;
    const std::string routePath = endpoint.substr(0, endpoint.find('?'));
    // method defaults to the allowed operation's own method for this path.
    std::string method = body.at("method").is_string() ? body.at("method").as_string() : "";
    if (method.empty()) {
      const Json ops = localai_allowed_operations(nullptr);
      for (const auto& op : ops.is_array() ? ops.array() : Json::Array{}) {
        if (op.at("path").as_string() == routePath) { method = op.at("method").as_string(); break; }
      }
      if (method.empty()) method = "POST";
    }
    std::transform(method.begin(), method.end(), method.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

    // The correlation id is the whole point of the ledger: it is what lets a
    // completion write-back be joined to the invocation that justified it.
    // Taken from the caller when supplied, so a caller that already has one
    // keeps it, and minted here otherwise so a record is never left unjoinable.
    const std::string correlationId = body.at("correlationId").is_string()
        ? body.at("correlationId").as_string()
        : make_id("localai-invocation");
    const std::string invocationId = make_id("localai-inv");
    const long long startedAt = now_ms();

    // Machine and sequence are recorded when the caller names them, and left
    // absent when it does not. An invocation with no authored occasion is a
    // detectable condition; inventing one would hide it.
    auto carry = [&](const char* key, Json::Object& into) {
      if (body.at(key).is_string() && !body.at(key).as_string().empty()) {
        into[key] = body.at(key).as_string();
      }
    };

    auto record = [&](bool success, const std::string& operationId,
                      const Json& response, const std::string& error) {
      Json::Object rec{
        {"id", invocationId},
        {"correlationId", correlationId},
        {"provider", std::string("localai")},
        {"endpoint", endpoint},
        {"method", method},
        {"startedAt", static_cast<double>(startedAt)},
        {"completedAt", static_cast<double>(now_ms())},
        {"success", success}
      };
      if (!operationId.empty()) rec["operationId"] = operationId;
      carry("machineName", rec);
      carry("sequenceId", rec);
      carry("requestClass", rec);
      carry("resultClass", rec);
      if (!error.empty()) rec["error"] = error;
      // The response is summarised, never stored whole. A ledger that holds
      // every RAG passage becomes the largest object in the process and is read
      // by nobody; what a trace needs is that evidence existed and where it
      // came from.
      if (!response.is_null()) {
        rec["evidence"] = Json::Object{
          {"uri", localAIBaseUrl + endpoint},
          {"shape", response.is_object() ? std::string("object")
                    : response.is_array() ? std::string("array")
                    : std::string("scalar")}
        };
        if (response.is_object() && response.at("confidence").is_number()) {
          rec["confidence"] = response.at("confidence").as_number();
        }
      }
      record_localai_invocation(Json(std::move(rec)));
    };

    auto refusal = [&](int status, const std::string& error) {
      return http::json_response(json::stringify(Json::Object{
        {"success", false}, {"endpoint", endpoint}, {"method", method},
        {"correlationId", correlationId}, {"invocationId", invocationId}, {"error", error}}), status);
    };
    const std::string operationId = operation_id_for(method, routePath);
    bool pathSafe = true;
    try { endpoint = normalize_endpoint(endpoint); } catch (const std::exception&) { pathSafe = false; }
    if (!pathSafe || operationId.empty()) {
      // Recorded before the refusal is returned. An attempt on a forbidden
      // endpoint is exactly the event M5's forbidden-endpoint check exists to
      // find, and it is the one an unrecorded path loses entirely.
      record(false, "", Json(nullptr), "endpoint is not allowed");
      return refusal(403, "localAI endpoint is not allowed");
    }
    try {
      std::string raw;
      if (method == "GET") {
        raw = http::get(localAIBaseUrl + endpoint);
      } else {
        Json payload = !body.at("payload").is_null() ? body.at("payload")
                     : !body.at("body").is_null() ? body.at("body") : Json(Json::Object{});
        raw = http::post_json(localAIBaseUrl + endpoint, json::stringify(payload));
      }
      Json parsed = json::parse(raw);
      record(true, operationId, parsed, "");
      return ok(Json::Object{{"success", true}, {"endpoint", endpoint}, {"method", method},
                             {"correlationId", correlationId}, {"invocationId", invocationId},
                             {"response", parsed}});
    } catch (const std::exception& e) {
      record(false, operationId, Json(nullptr), e.what());
      return refusal(502, e.what());
    }
  }

  // The configured allow-list: allowedOperations on the localai integration of
  // INTEGRATIONS_CONFIG. Empty when the config carries none -- deny by default.
  // `source` receives the config path when a list was found.
  Json localai_allowed_operations(std::string* source) const {
    std::lock_guard<std::mutex> lock(integrationMutex);
    const Json& items = integrationConfig.at("integrations");
    for (const auto& item : items.is_array() ? items.array() : Json::Array{}) {
      if (item.at("kind").as_string() != "localai") continue;
      const Json& ops = item.at("allowedOperations");
      if (!ops.is_array()) break;
      if (source) *source = integrationConfigPath;
      return ops;
    }
    return Json::Array{};
  }

  // The catalogue's own id for this endpoint, so the ledger names the operation
  // the deployment permits rather than a path this code invented. Empty when
  // the endpoint is not in the catalogue, which is itself the finding.
  std::string operation_id_for(const std::string& method, const std::string& path) const {
    const Json allowed = localai_allowed_operations(nullptr);
    if (!allowed.is_array()) return {};
    for (const auto& e : allowed.array()) {
      std::string m = e.at("method").as_string();
      std::transform(m.begin(), m.end(), m.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
      // Exact (method, path): no prefixes, no "/" wildcard (SURFACE_SPEC.md).
      if (m == method && e.at("path").as_string() == path) return e.at("id").as_string();
    }
    return {};
  }

  static Json parse_json_or_null(const std::string& raw) {
    try {
      return json::parse(raw);
    } catch (...) {
      return Json(nullptr);
    }
  }

  // The bearer only when OPENAI_API_KEY is set; its absence is not an error,
  // since the default provider is the local LLM (RealityEngine_CI#692).
  std::map<std::string, std::string> openai_headers() const {
    if (openaiApiKey.empty()) return {};
    return {
      {"Authorization", "Bearer " + openaiApiKey}
    };
  }

  static void assert_openai_response_ready(const Json& response) {
    if (response.at("error").is_object()) {
      throw std::runtime_error(json::stringify(response.at("error")));
    }
    const std::string status = response.at("status").as_string();
    if (!status.empty() && status != "completed") {
      throw std::runtime_error("OpenAI response did not complete: " + status);
    }
    if (response.at("refusal").is_string() && !response.at("refusal").as_string().empty()) {
      throw std::runtime_error("OpenAI response refused: " + response.at("refusal").as_string());
    }
    const Json& output = response.at("output");
    if (!output.is_array()) return;
    for (const auto& item : output.array()) {
      const Json& content = item.at("content");
      if (!content.is_array()) continue;
      for (const auto& part : content.array()) {
        if (part.at("type").as_string() == "refusal") {
          throw std::runtime_error("OpenAI response refused");
        }
        if (part.at("refusal").is_string() && !part.at("refusal").as_string().empty()) {
          throw std::runtime_error("OpenAI response refused: " + part.at("refusal").as_string());
        }
      }
    }
  }

  static std::string openai_response_text(const Json& response) {
    if (response.at("output_text").is_string()) return response.at("output_text").as_string();
    const Json& output = response.at("output");
    if (!output.is_array()) return "";
    std::ostringstream text;
    for (const auto& item : output.array()) {
      const Json& content = item.at("content");
      if (!content.is_array()) continue;
      for (const auto& part : content.array()) {
        std::string type = part.at("type").as_string();
        if ((type == "output_text" || type == "text") && part.at("text").is_string()) {
          if (text.tellp() > 0) text << "\n";
          text << part.at("text").as_string();
        }
      }
    }
    return text.str();
  }

  // Models Ollama refuses `format` for ("structured output is unavailable").
  // The same list, and the same rule, are in the LSP, Scala and TypeScript PEs:
  // all three engines must send or omit `format` identically for a model
  // (RealityEngine_CI docs/OLLAMA_INTEGRATION.md, "Structured output").
  static bool ollama_model_supports_structured_output(const std::string& model) {
    static const char* const kNoStructuredOutput[] = {"nemotron-3-nano"};
    const std::string family = model.substr(0, model.find(':'));
    for (const char* known : kNoStructuredOutput) {
      if (family == known) return false;
    }
    return true;
  }

  Json build_ollama_payload(const DispatchRecord& record, const Json& body, const std::string& model, const Json& mapping) const {
    if (body.at("payload").is_object()) return body.at("payload");
    const bool supportsStructured = ollama_model_supports_structured_output(model);
    const bool sendFormat = body.at("format").is_string() || body.at("formatJson").as_bool(supportsStructured);
    std::string systemPrompt = body.at("systemPrompt").as_string(
      "You are a local PE-controlled Ollama adapter. Analyze the trigger envelope and respond as JSON. "
      "When committing a PE completion, include a numeric values array matching the configured source mapping.");
    // No `format` to constrain the reply: say what it must contain, in the prompt.
    if (!sendFormat) systemPrompt += completion_contract_prompt(mapping);
    const std::string userPrompt = body.at("prompt").as_string(
      "Review this RealityEngine trigger envelope and produce a concise JSON result for PE completion ingest.");
    Json::Array messages{
      Json::Object{{"role", "system"}, {"content", systemPrompt}},
      Json::Object{{"role", "user"}, {"content", userPrompt + "\n\n" + json::stringify(record.envelope)}}
    };
    Json::Object payload{
      {"model", model},
      {"stream", false},
      {"messages", messages}
    };
    if (body.at("format").is_string()) payload["format"] = body.at("format").as_string();
    else if (sendFormat) payload["format"] = "json";
    // Reasoning adds nothing to filling in named fields and made replies slower
    // and less reliable on the models that cannot take `format` (measured on
    // nemotron-3-nano: 8/8 valid at 0.4 s with thinking off, 6/8 at 2-8 s on).
    if (!supportsStructured) payload["think"] = false;
    if (body.at("options").is_object()) payload["options"] = body.at("options");
    return Json(payload);
  }

  http::Response dispatch_ollama(const Json& body) {
    if (!body.is_object()) return http::error_response("Ollama dispatch body must be a JSON object", 400);
    const std::string dispatchId = body.at("dispatchId").as_string(body.at("id").as_string());
    if (dispatchId.empty()) return http::error_response("Ollama dispatch requires dispatchId", 400);
    auto maybeRecord = dispatch_record_snapshot(dispatchId);
    if (!maybeRecord) return http::error_response("Dispatch record not found", 404);
    DispatchRecord record = *maybeRecord;

    const std::string model = body.at("model").as_string(ollamaModel);
    const std::string sourceMappingId = body.at("sourceMappingId").as_string(ollamaCompletionSourceMappingId);
    Json completionMapping = sourceMappingId.empty() ? Json(nullptr) : configured_source_mapping(sourceMappingId);
    if (!sourceMappingId.empty() && !completionMapping.is_object()) return http::error_response("Unknown sourceMappingId \"" + sourceMappingId + "\"", 404);
    (void)update_dispatch_record(dispatchId, Json::Object{
      {"status", "delivering"},
      {"adapter", "ollama"},
      {"provider", "ollama"},
      {"incrementAttempts", true},
      {"clearError", true},
      {"providerReceipt", Json::Object{
        {"baseUrl", ollamaBaseUrl},
        {"model", model}
      }}
    });

    try {
      Json payload = build_ollama_payload(record, body, model, completionMapping);
      std::string raw = http::post_json(ollamaBaseUrl + "/api/chat", json::stringify(payload));
      Json response = json::parse(raw);
      std::string content = response.at("message").at("content").as_string(response.at("response").as_string());
      Json contentJson = parse_json_or_null(content);

      Json completionResult = nullptr;
      bool completionCommitted = false;
      if (body.at("commitCompletion").as_bool(true) && !sourceMappingId.empty()) {
        Json values = body.at("values").is_array() ? validate_completion_values_array(body.at("values")) : completion_values_from_content(contentJson, completionMapping);
        Json::Object completionBody{
          {"provider", "ollama"},
          {"agent", record.target.empty() ? "ollama" : record.target},
          {"sourceMappingId", sourceMappingId},
          // Top level, where completion_caused_by reads it: inside metadata it
          // named nothing, and this commit reported causedBy null (CI#916).
          {"dispatchId", dispatchId},
          {"correlationId", record.correlationId},
          {"envelopeId", record.envelopeId},
          {"completionId", make_id("ollama-completion")},
          {"values", values},
          {"metadata", Json::Object{
            {"model", model},
            {"dispatchId", dispatchId},
            {"content", content}
          }},
          {"triggerPush", body.at("triggerPush").as_bool(false)}
        };
        http::Response completionResponse = ingest_completion(Json(completionBody));
        completionResult = parse_json_or_null(completionResponse.body);
        completionCommitted = completionResponse.status >= 200 && completionResponse.status < 300;
        if (!completionCommitted) throw std::runtime_error("completion ingest failed: " + completionResponse.body);
      }

      (void)update_dispatch_record(dispatchId, Json::Object{
        {"status", "delivered"},
        {"adapter", "ollama"},
        {"provider", "ollama"},
        {"externalRunId", response.at("created_at").as_string(make_id("ollama-run"))},
        {"providerReceipt", Json::Object{
          {"baseUrl", ollamaBaseUrl},
          {"model", model},
          {"content", content},
          {"completionCommitted", completionCommitted}
        }}
      });

      return ok(Json::Object{
        {"success", true},
        {"dispatchId", dispatchId},
        {"provider", "ollama"},
        {"model", model},
        {"response", response},
        {"contentJson", contentJson},
        {"completionCommitted", completionCommitted},
        {"completion", completionResult},
        {"receipt", Json::Object{
          {"provider", "ollama"},
          {"adapter", "ollama"},
          {"status", "sent"},
          {"externalRunId", response.at("created_at").as_string()},
          {"providerReceipt", Json::Object{{"model", model}, {"completionCommitted", completionCommitted}}}
        }}
      });
    } catch (const std::exception& e) {
      (void)update_dispatch_record(dispatchId, Json::Object{
        {"status", "failed"},
        {"adapter", "ollama"},
        {"provider", "ollama"},
        {"error", e.what()},
        {"providerReceipt", Json::Object{
          {"baseUrl", ollamaBaseUrl},
          {"model", model}
        }}
      });
      return http::json_response(json::stringify(Json::Object{
        {"success", false},
        {"dispatchId", dispatchId},
        {"provider", "ollama"},
        {"model", model},
        {"error", e.what()},
        {"receipt", Json::Object{
          {"provider", "ollama"},
          {"adapter", "ollama"},
          {"status", "failed"},
          {"error", e.what()},
          {"providerReceipt", Json::Object{{"model", model}}}
        }}
      }), 502);
    }
  }

  Json build_openai_payload(const DispatchRecord& record, const Json& body, const std::string& model, const std::string& sourceMappingId) const {
    if (body.at("payload").is_object()) return body.at("payload");
    const Json mapping = sourceMappingId.empty() ? Json(nullptr) : configured_source_mapping(sourceMappingId);
    std::string instructions = body.at("instructions").as_string(
      "You are a PE-controlled OpenAI adapter. Analyze the trigger envelope and respond as JSON. "
      "When committing a PE completion, include a numeric values array matching the configured source mapping.");
    const std::string prompt = body.at("prompt").as_string(
      "Review this RealityEngine trigger envelope and produce a concise JSON result for PE completion ingest.");
    Json::Object payload{
      {"model", model},
      {"instructions", instructions},
      {"input", prompt + "\n\n" + json::stringify(record.envelope)},
      {"store", body.at("store").as_bool(true)},
      {"stream", false},
      {"metadata", Json::Object{
        {"dispatchId", record.id},
        {"envelopeId", record.envelopeId},
        {"correlationId", record.correlationId},
        {"target", record.target}
      }}
    };
    if (body.at("maxOutputTokens").is_number()) payload["max_output_tokens"] = body.at("maxOutputTokens");
    if (body.at("temperature").is_number()) payload["temperature"] = body.at("temperature");
    if (body.at("reasoning").is_object()) payload["reasoning"] = body.at("reasoning");
    // A request's own `text`, or an explicit `responseFormatMode`, wins. A
    // model that cannot take a schema gets no `text.format` and the completion
    // contract in its instructions instead, byte for byte the text the Ollama
    // route appends (owner ruling 2026-11-01, SURFACE_SPEC.md § Integrations;
    // RealityEngine_CI#693).
    if (body.at("text").is_object()) payload["text"] = body.at("text");
    else if (body.at("responseFormatMode").is_string()) {
      if (body.at("responseFormatMode").as_string() == "json-object") payload["text"] = Json::Object{{"format", Json::Object{{"type", "json_object"}}}};
      else payload["text"] = openai_text_format_for_mapping(mapping);
    } else if (ollama_model_supports_structured_output(model)) payload["text"] = openai_text_format_for_mapping(mapping);
    else payload["instructions"] = instructions + completion_contract_prompt(mapping);
    return Json(payload);
  }

  http::Response dispatch_openai(const Json& body) {
    if (!body.is_object()) return http::error_response("OpenAI dispatch body must be a JSON object", 400);
    const std::string dispatchId = body.at("dispatchId").as_string(body.at("id").as_string());
    if (dispatchId.empty()) return http::error_response("OpenAI dispatch requires dispatchId", 400);
    auto maybeRecord = dispatch_record_snapshot(dispatchId);
    if (!maybeRecord) return http::error_response("Dispatch record not found", 404);
    DispatchRecord record = *maybeRecord;

    const std::string model = body.at("model").as_string(openaiModel);
    const std::string sourceMappingId = body.at("sourceMappingId").as_string(openaiCompletionSourceMappingId);
    Json completionMapping = sourceMappingId.empty() ? Json(nullptr) : configured_source_mapping(sourceMappingId);
    if (!sourceMappingId.empty() && !completionMapping.is_object()) return http::error_response("Unknown sourceMappingId \"" + sourceMappingId + "\"", 404);
    (void)update_dispatch_record(dispatchId, Json::Object{
      {"status", "delivering"},
      {"adapter", "openai"},
      {"provider", "openai"},
      {"incrementAttempts", true},
      {"clearError", true},
      {"providerReceipt", Json::Object{
        {"baseUrl", openaiBaseUrl},
        {"model", model},
        {"endpoint", "/responses"}
      }}
    });

    try {
      Json payload = build_openai_payload(record, body, model, sourceMappingId);
      std::string raw = http::request_json("POST", openaiBaseUrl + "/responses", json::stringify(payload), openai_headers());
      Json response = json::parse(raw);
      assert_openai_response_ready(response);
      std::string content = openai_response_text(response);
      Json contentJson = parse_json_or_null(content);

      Json completionResult = nullptr;
      bool completionCommitted = false;
      if (body.at("commitCompletion").as_bool(true) && !sourceMappingId.empty()) {
        Json values = body.at("values").is_array() ? validate_completion_values_array(body.at("values")) : completion_values_from_content(contentJson, completionMapping);
        Json::Object completionBody{
          {"provider", "openai"},
          {"agent", record.target.empty() ? "openai" : record.target},
          {"sourceMappingId", sourceMappingId},
          // Top level, where completion_caused_by reads it: inside metadata it
          // named nothing, and this commit reported causedBy null (CI#916).
          {"dispatchId", dispatchId},
          {"correlationId", record.correlationId},
          {"envelopeId", record.envelopeId},
          {"completionId", response.at("id").as_string(make_id("openai-completion"))},
          {"values", values},
          {"metadata", Json::Object{
            {"model", model},
            {"dispatchId", dispatchId},
            {"responseId", response.at("id").as_string()},
            {"content", content}
          }},
          {"triggerPush", body.at("triggerPush").as_bool(false)}
        };
        http::Response completionResponse = ingest_completion(Json(completionBody));
        completionResult = parse_json_or_null(completionResponse.body);
        completionCommitted = completionResponse.status >= 200 && completionResponse.status < 300;
        if (!completionCommitted) throw std::runtime_error("completion ingest failed: " + completionResponse.body);
      }

      (void)update_dispatch_record(dispatchId, Json::Object{
        {"status", "delivered"},
        {"adapter", "openai"},
        {"provider", "openai"},
        {"externalRunId", response.at("id").as_string()},
        {"providerReceipt", Json::Object{
          {"baseUrl", openaiBaseUrl},
          {"model", model},
          {"responseId", response.at("id").as_string()},
          {"status", response.at("status").as_string()},
          {"completionCommitted", completionCommitted}
        }}
      });

      return ok(Json::Object{
        {"success", true},
        {"dispatchId", dispatchId},
        {"provider", "openai"},
        {"model", model},
        {"response", response},
        {"contentJson", contentJson},
        {"completionCommitted", completionCommitted},
        {"completion", completionResult},
        {"receipt", Json::Object{
          {"provider", "openai"},
          {"adapter", "openai"},
          {"status", "sent"},
          {"externalRunId", response.at("id").as_string()},
          {"providerReceipt", Json::Object{{"model", model}, {"completionCommitted", completionCommitted}}}
        }}
      });
    } catch (const std::exception& e) {
      (void)update_dispatch_record(dispatchId, Json::Object{
        {"status", "failed"},
        {"adapter", "openai"},
        {"provider", "openai"},
        {"error", e.what()},
        {"providerReceipt", Json::Object{
          {"baseUrl", openaiBaseUrl},
          {"model", model},
          {"endpoint", "/responses"}
        }}
      });
      return http::json_response(json::stringify(Json::Object{
        {"success", false},
        {"dispatchId", dispatchId},
        {"provider", "openai"},
        {"model", model},
        {"error", e.what()},
        {"receipt", Json::Object{
          {"provider", "openai"},
          {"adapter", "openai"},
          {"status", "failed"},
          {"error", e.what()},
          {"providerReceipt", Json::Object{{"model", model}, {"endpoint", "/responses"}}}
        }}
      }), 502);
    }
  }

  http::Response dispatch_acp(const Json& body) {
    if (!body.is_object()) return http::error_response("ACP dispatch body must be a JSON object", 400);
    const std::string dispatchId = body.at("dispatchId").as_string(body.at("id").as_string());
    if (dispatchId.empty()) return http::error_response("ACP dispatch requires dispatchId", 400);
    auto maybeRecord = dispatch_record_snapshot(dispatchId);
    if (!maybeRecord) return http::error_response("Dispatch record not found", 404);
    DispatchRecord record = *maybeRecord;

    const std::string targetAgent = body.at("targetAgent").as_string(
      body.at("agent").as_string(record.target.empty() ? acpTargetAgent : record.target));
    const std::string sessionKey = body.at("sessionKey").as_string(acpSessionKey);
    const std::string sourceMappingId = body.at("sourceMappingId").as_string(acpCompletionSourceMappingId);
    const std::string prompt = body.at("prompt").as_string(
      "Handle this RealityEngine trigger envelope through the configured OpenClaw ACP session and return a PE completion values array.");
    const std::string externalRunId = body.at("externalRunId").as_string(make_id("acp-handoff"));

    Json::Object handoff{
      {"protocol", "ACP"},
      {"surface", acpSurface},
      {"platform", acpPlatform},
      {"adapter", "openclaw-xacp"},
      {"command", body.at("command").as_string(acpCommand)},
      {"gatewayUrl", body.at("gatewayUrl").as_string(acpGatewayUrl)},
      {"sessionKey", sessionKey.empty() ? Json(nullptr) : Json(sessionKey)},
      {"targetAgent", targetAgent},
      {"completionEndpoint", "/api/integrations/completions"},
      {"completionSourceMappingId", sourceMappingId},
      {"noWaitDispatch", true},
      {"prompt", prompt},
      {"dispatchId", dispatchId},
      {"envelopeId", record.envelopeId},
      {"correlationId", record.correlationId}
    };
    if (body.at("metadata").is_object()) handoff["metadata"] = body.at("metadata");

    (void)update_dispatch_record(dispatchId, Json::Object{
      {"status", body.at("status").as_string("accepted")},
      {"adapter", "openclaw-xacp"},
      {"provider", "acp"},
      {"externalRunId", externalRunId},
      {"incrementAttempts", body.at("incrementAttempts").as_bool(true)},
      {"clearError", true},
      {"providerReceipt", Json::Object(handoff)}
    });

    return http::json_response(json::stringify(Json::Object{
      {"success", true},
      {"accepted", true},
      {"dispatchId", dispatchId},
      {"provider", "acp"},
      {"platform", acpPlatform},
      {"surface", acpSurface},
      {"externalRunId", externalRunId},
      {"noWaitDispatch", true},
      {"handoff", Json(handoff)}
    }), 202);
  }

  Json bootstrap_localai() {
    Json::Array registeredSensors;
    Json::Array skippedSensors;
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      const long long now = now_ms();
      for (const auto& spec : localai_sensor_specs()) {
        if (sensor_exists(spec.sensorId)) {
          skippedSensors.emplace_back(spec.sensorId);
          continue;
        }
        auto src = engine.add_source(sensor_source(spec));
        registeredSensors.push_back(to_json(src, now));
      }
    }

    Json::Array importedMachines;
    Json::Array skippedMachines;
    Json::Array failedMachines;
    auto names = existing_machine_names();
    for (const auto& filename : localai_machine_files()) {
      std::filesystem::path path = std::filesystem::path(localAIMachinesDirectory) / filename;
      try {
        std::ifstream in(path);
        if (!in) {
          failedMachines.push_back(Json::Object{{"file", filename}, {"error", "not found"}});
          continue;
        }
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Machine machine = load_machine_from_json_string(raw);
        if (names.count(machine.name)) {
          skippedMachines.emplace_back(machine.name);
          continue;
        }
        Json response = json::parse(http::post_json(realityEngineUrl + "/api/machines", raw));
        Json imported = response.at("machine").is_object() ? response.at("machine") : machine.to_json();
        sync_test_sources_from_machine(imported);
        importedMachines.push_back(imported);
        names.insert(machine.name);
      } catch (const std::exception& e) {
        failedMachines.push_back(Json::Object{{"file", filename}, {"error", e.what()}});
      }
    }

    return Json::Object{
      {"success", true},
      {"registeredSensors", registeredSensors},
      {"skippedSensors", skippedSensors},
      {"importedMachines", importedMachines},
      {"skippedMachines", skippedMachines},
      {"failedMachines", failedMachines},
      {"localAIBaseUrl", localAIBaseUrl},
      {"machineDirectory", localAIMachinesDirectory},
    };
  }

  // Internal ingest path used by the MQTT bridge.  Mirrors the body of
  // ingest_signal() minus the HTTP shell: takes the same stateMutex, calls
  // engine.update_sensor_value()/add_source(), then broadcasts a state
  // update over the WebSocket hub so visualizers see the live signal.
  // Errors are logged (no caller to return an HTTP error to).  Per the
  // design rule, MQTT-sourced signals enter via exactly the same path as
  // HTTP /api/signals — nothing downstream knows or cares that the values
  // came from an MQTT broker.
  // Enabling the bridge is the MQTT integration registering, so it declares the
  // sources its rules fix there and then, inactive, before any message
  // (RealityEngine_CI#163 points 1 and 2a; #1199: cpp, lsp, rust and go used to
  // create them on first signal only, so a voter's MQTT source count depended
  // on what the broker happened to deliver). A source that already exists is
  // left as it is. feed_mqtt_signal() then finds it by sensorId and earns its
  // activity through update_sensor_value(). Returns how many were declared.
  size_t declare_mqtt_sources(const mqtt::MappingRegistry& registry) {
    size_t declared = 0;
    std::lock_guard<std::mutex> lock(stateMutex);
    for (const auto& d : registry.declarable_sources()) {
      if (sensor_source_by_id(d.sensorId)) continue;
      SourceConfig source;
      source.kind = "sensor";
      source.name = "mqtt:" + d.topic;
      source.sensorId = d.sensorId;
      source.region = { d.offset, d.length };
      source.ttlMs = d.ttlMs > 0 ? d.ttlMs : 30000;
      source.origin = "mqtt";
      engine.add_source(source);
      ++declared;
    }
    return declared;
  }

  void feed_mqtt_signal(const std::string& sensorId,
                        int offset, int length,
                        const Vector& values,
                        long ttlMs,
                        const std::string& topic,
                        const std::string& mappingId) {
    if (values.empty()) return;
    if (static_cast<int>(values.size()) != length) return;
    SourceConfig source;
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      bool updated = engine.update_sensor_value(sensorId, values);
      if (updated) {
        if (auto existing = sensor_source_by_id(sensorId)) source = *existing;
      } else {
        source.kind = "sensor";
        source.name = "mqtt:" + topic;
        source.sensorId = sensorId;
        source.region = { offset, length };
        source.ttlMs = ttlMs > 0 ? ttlMs : 30000;
        // Auto-provisioned while delivering a value, so it comes out active —
        // but by earning it below, not by asserting it here. add_source()
        // derives the flag from lastValue/lastUpdated, which is what keeps the
        // MQTT path from being a second origin of activity.
        source.lastValue = values;
        source.lastUpdated = now_ms();
        source.causedBy = currentRequestClock;
        source.origin = "mqtt";
        source = engine.add_source(source);
      }
    }
    hub_broadcast(json::stringify(Json::Object{
      {"type", "mqtt-ingest"},
      {"topic", topic},
      {"mappingId", mappingId},
      {"sensorId", sensorId},
      {"source", to_json(source)},
      {"timestamp", static_cast<double>(now_ms())},
    }));
  }

  http::Response ingest_signal(const Json& body) {
    Vector values = json::to_numbers(body.at("values"));
    if (values.empty()) return http::error_response("values must be a non-empty array", 400);
    const std::string signalOrigin = body.at("origin").as_string("signal");

    SourceConfig source;
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      bool updated = false;
      if (body.at("sensorId").is_string()) {
        const std::string sensorId = body.at("sensorId").as_string();
        updated = engine.update_sensor_value(sensorId, values);
        if (updated) source = sensor_source_by_id(sensorId).value_or(source);
        if (!updated && body.at("region").is_object()) {
          source.kind = "sensor";
          // A declared sensorId is the source's identity on every runtime
          // (RealityEngine_CI#518): `healthkit.sleep` from integrations.json is
          // the same id here as on LSP and Scala, so a later K-line can
          // re-attach to it. Only undeclared identity is minted.
          source.id = sensorId;
          source.name = body.at("name").as_string(sensorId);
          source.sensorId = sensorId;
          source.region = {
            static_cast<int>(body.at("region").at("offset").as_number()),
            static_cast<int>(body.at("region").at("length").as_number()),
          };
          // No `active` from the body: the value arriving in this same request
          // is what makes the source live, and add_source() derives the flag
          // from it.
          source.ttlMs = static_cast<long>(body.at("ttlMs").as_number(30000));
          source.lastValue = values;
          source.lastUpdated = now_ms();
        source.causedBy = currentRequestClock;
          source.origin = signalOrigin;
          source = engine.add_source(source);
          updated = true;
        }
        if (!updated) return http::error_response("No sensor source with sensorId \"" + sensorId + "\"", 404);
      } else if (body.at("region").is_object()) {
        source.kind = "sensor";
        source.name = body.at("name").as_string("external/signal");
        source.sensorId = body.at("name").as_string(make_id("external-sensor"));
        source.region = {
          static_cast<int>(body.at("region").at("offset").as_number()),
          static_cast<int>(body.at("region").at("length").as_number()),
        };
        // Same as above — activity comes from the value, not from this line.
        source.ttlMs = static_cast<long>(body.at("ttlMs").as_number(30000));
        source.lastValue = values;
        source.lastUpdated = now_ms();
        source.causedBy = currentRequestClock;
        source.origin = signalOrigin;
        source = engine.add_source(source);
        updated = true;
      } else {
        return http::error_response("signal requires sensorId or region", 400);
      }
    }

    Json response = Json::Object{
      {"success", true},
      {"timestamp", static_cast<double>(now_ms())},
      {"source", source.id.empty() ? Json(nullptr) : to_json(source)},
    };
    if (body.at("triggerPush").as_bool(false)) {
      response.object()["push"] = json::parse(do_push(!body.at("compactPush").as_bool(false), false).body);
    }
    broadcast_state();
    return ok(response);
  }

  // A completion's causedBy (RealityEngine_CI#600): the clock of the dispatch
  // it completes. The PE's own record wins -- `dispatchId` naming a record
  // still in the ledger -- else the sender's echo, a well-formed
  // {instance, lamport} in the body, else null.
  Json completion_caused_by(const Json& body) {
    const std::string dispatchId = body.at("dispatchId").as_string();
    if (!dispatchId.empty()) {
      std::lock_guard<std::mutex> lock(dispatchMutex);
      auto it = dispatchRecords.find(dispatchId);
      if (it != dispatchRecords.end() && it->second.clock.is_object()) return it->second.clock;
    }
    const Json& echo = body.at("causedBy");
    const std::string echoInstance = echo.at("instance").as_string();
    // The header's form: a canonical UUID in lower case.
    const bool lowerUuid = InstanceClock::canonical_uuid(echoInstance) &&
        std::none_of(echoInstance.begin(), echoInstance.end(), [](unsigned char c) { return std::isupper(c) != 0; });
    if (echo.is_object() && echo.at("instance").is_string() && lowerUuid && echo.at("lamport").is_number()) {
      const double lamport = echo.at("lamport").as_number();
      if (lamport >= 0 && lamport <= static_cast<double>(InstanceClock::kMaxLamport) && lamport == static_cast<double>(static_cast<long long>(lamport)))
        return Json::Object{{"instance", echoInstance}, {"lamport", lamport}};
    }
    return nullptr;
  }

  http::Response ingest_completion(const Json& originalBody) {
    Json body=originalBody;
    if(body.is_object()&&(body.object().count("cloneId")||body.object().count("generation"))) {
      try {
        auto cs=read_clones(false);const auto& c=clone_composition::destination(body,cs);
        std::string sid="clone-completion:"+c.key();body.object()["sensorId"]=sid;
        body.object()["region"]=Json::Object{{"offset",c.input},{"length",c.inputLength}};
        body.object()["triggerPush"]=false;body.object()["active"]=true;
      }catch(const clone_composition::Error& e){return http::error_response(e.what(),e.status);}
       catch(const std::exception& e){return http::error_response(e.what(),502);}
    }

    if (!body.is_object()) return http::error_response("completion body must be a JSON object", 400);

    const std::string sourceMappingId = body.at("sourceMappingId").as_string(body.at("mappingId").as_string());
    Json mapping = Json::Object{};
    if (!sourceMappingId.empty()) {
      mapping = configured_source_mapping(sourceMappingId);
      if (!mapping.is_object()) return http::error_response("Unknown sourceMappingId \"" + sourceMappingId + "\"", 404);
    }
    if (body.at("sourceMapping").is_object()) mapping = merge_objects(mapping, body.at("sourceMapping"));
    std::string provider = body.at("provider").as_string("external");
    std::string agent = body.at("agent").as_string(body.at("agentId").as_string("agent"));
    std::string sensorId = body.at("sensorId").as_string(mapping.at("sensorId").as_string());
    if (sensorId.empty() && mapping.at("sensorIdTemplate").is_string()) {
      sensorId = mapping.at("sensorIdTemplate").as_string();
      sensorId = replace_all(sensorId, "{provider}", source_id_part(provider));
      sensorId = replace_all(sensorId, "{agent}", source_id_part(agent));
      sensorId = replace_all(sensorId, "{correlationId}", source_id_part(body.at("correlationId").as_string()));
      sensorId = replace_all(sensorId, "{envelopeId}", source_id_part(body.at("envelopeId").as_string()));
    }
    if (sensorId.empty()) sensorId = "agent." + source_id_part(agent) + ".completion";

    Json::Object signal;
    signal["sensorId"] = sensorId;
    signal["name"] = body.at("name").as_string(mapping.at("name").as_string("agent:" + provider + "/" + agent + "/completion"));
    // The envelope's own region wins, falling back to the source mapping —
    // the same body-then-mapping precedence as name, values and ttlMs around
    // it. Reading it from the mapping alone meant a self-describing
    // completion (region in the body, no sourceMappingId) reached
    // ingest_signal with no region at all, and that is the one path where a
    // sensorId with no existing source is rejected rather than materialized.
    // External providers commit asynchronously and have no registration step,
    // so an envelope has to be able to place its own signal; LSP and Scala
    // both already created the source here (#24).
    if (body.at("region").is_object()) signal["region"] = body.at("region");
    else if (mapping.at("region").is_object()) signal["region"] = mapping.at("region");
    signal["values"] = body.at("values").is_array() ? body.at("values") : mapping.at("values");
    signal["active"] = mapping.at("active").as_bool(body.at("active").as_bool(true));
    signal["ttlMs"] = body.at("ttlMs").is_number() ? body.at("ttlMs") : mapping.at("ttlMs").is_number() ? mapping.at("ttlMs") : Json(300000);
    signal["triggerPush"] = body.at("triggerPush").as_bool(false);
    signal["compactPush"] = body.at("compactPush").as_bool(true);
    signal["origin"] = provider;

    http::Response signalResponse = ingest_signal(Json(signal));
    if (signalResponse.status < 200 || signalResponse.status >= 300) return signalResponse;

    Json signalResult = json::parse(signalResponse.body);
    const Json causedBy = completion_caused_by(body);
    const Json completionClock = event_clock_json(participantClock, participantClock.send());
    Json::Object completion{
      {"provider", provider},
      {"agent", agent},
      {"sensorId", sensorId},
      {"sourceMappingId", sourceMappingId},
      {"correlationId", body.at("correlationId").as_string()},
      {"envelopeId", body.at("envelopeId").as_string()},
      {"completionId", body.at("completionId").as_string(body.at("id").as_string())},
      {"receivedAt", static_cast<double>(now_ms())},
      {"clock", completionClock},
      {"causedBy", causedBy}
    };
    if (body.at("metadata").is_object()) completion["metadata"] = body.at("metadata");

    hub_broadcast(json::stringify(Json::Object{
      {"type", "agent.completion.received"},
      {"provider", provider},
      {"agent", agent},
      {"sensorId", sensorId},
      {"sourceMappingId", sourceMappingId},
      {"correlationId", body.at("correlationId").as_string()},
      {"envelopeId", body.at("envelopeId").as_string()},
      {"clock", completionClock},
      {"causedBy", causedBy},
      {"timestamp", static_cast<double>(now_ms())},
    }));

    return ok(Json::Object{
      {"success", true},
      {"completion", Json(completion)},
      {"signal", signalResult}
    });
  }

  Json resolve_source_mapping_from_body(const Json& body, const std::string& defaultMappingId) const {
    const std::string sourceMappingId = body.at("sourceMappingId").as_string(body.at("mappingId").as_string(defaultMappingId));
    Json mapping = Json::Object{};
    if (!sourceMappingId.empty()) mapping = configured_source_mapping(sourceMappingId);
    if (!sourceMappingId.empty() && !mapping.is_object()) throw std::runtime_error("Unknown sourceMappingId \"" + sourceMappingId + "\"");
    if (body.at("sourceMapping").is_object()) mapping = merge_objects(mapping, body.at("sourceMapping"));
    if (mapping.is_object() && !sourceMappingId.empty()) mapping.object()["id"] = sourceMappingId;
    return mapping;
  }

  // ── HealthKit AI-model helpers ──────────────────────────────────────────

  // Collapse "HKQuantityTypeIdentifierHeartRate" → "heartrate" for sensorId slugs.
  // Mirrors compactHKIdentifier in AI HealthKitBridge.ts.
  static std::string compact_hk_identifier(const std::string& type) {
    static const std::vector<std::string> prefixes = {
      "HKQuantityTypeIdentifier", "HKCategoryTypeIdentifier",
      "HKWorkoutTypeIdentifier",  "HKCorrelationTypeIdentifier",
      "HKDocumentTypeIdentifier", "HKClinicalTypeIdentifier",
      "HKSeriesTypeIdentifier",   "HKTypeIdentifier",
    };
    std::string stripped = type;
    for (const auto& p : prefixes) {
      if (type.size() >= p.size() && type.substr(0, p.size()) == p) {
        stripped = type.substr(p.size());
        break;
      }
    }
    std::string out;
    for (char c : stripped) if (std::isalnum(static_cast<unsigned char>(c))) out += std::tolower(c);
    return out.empty() ? "unknown" : out;
  }

  // Priority: mapping.sensorId > sensorIdTemplate (tokens: {type},{sampleType},{source},{provider},{agent}) > slug.
  static std::string derive_hk_sensor_id(
      const std::string& type, const std::string& source_name, const Json& mapping) {
    const std::string fixed = mapping.at("sensorId").as_string();
    if (!fixed.empty()) return fixed;
    const std::string tpl = mapping.at("sensorIdTemplate").as_string();
    if (!tpl.empty()) {
      std::string id = tpl;
      id = replace_all(id, "{type}",       source_id_part(type));
      id = replace_all(id, "{sampleType}", source_id_part(type));
      id = replace_all(id, "{source}",     source_id_part(source_name));
      id = replace_all(id, "{provider}",   "healthkit");
      id = replace_all(id, "{agent}",      source_id_part(source_name));
      return id;
    }
    const std::string slug   = compact_hk_identifier(type);
    const std::string suffix = source_name.empty() ? "" : "." + source_id_part(source_name);
    return "hk." + slug + suffix;
  }

  // Two-level lookup: healthkit:<type>:<sourceName> wins over healthkit:<type>.
  Json lookup_hk_mapping(const std::string& type, const std::string& source_name) const {
    if (!source_name.empty()) {
      Json specific = configured_source_mapping("healthkit:" + type + ":" + source_name);
      if (specific.is_object()) return specific;
    }
    return configured_source_mapping("healthkit:" + type);
  }

  Json ingest_healthkit_one(const Json& body) {
    const std::string type        = body.at("type").as_string(body.at("sampleType").as_string());
    const std::string source_name = body.at("sourceName").as_string();

    if (type.empty())
      return Json::Object{{"unmapped", true}, {"type", type},
                          {"sourceName", source_name}, {"reason", "sample.type is required"}};

    Vector values;
    if (body.at("values").is_array()) {
      values = json::to_numbers(body.at("values"));
    } else if (body.at("value").is_number()) {
      values = { body.at("value").as_number() };
    }
    if (values.empty())
      return Json::Object{{"unmapped", true}, {"type", type},
                          {"sourceName", source_name}, {"reason", "sample.value must be a finite number"}};

    const std::string sourceMappingId = body.at("sourceMappingId").as_string(body.at("mappingId").as_string());
    Json mapping = Json::Object{};
    if (!sourceMappingId.empty()) {
      mapping = configured_source_mapping(sourceMappingId);
      if (!mapping.is_object())
        return Json::Object{{"unmapped", true}, {"type", type}, {"sourceName", source_name},
                            {"sourceMappingId", sourceMappingId},
                            {"reason", "unknown sourceMappingId \"" + sourceMappingId + "\""}};
      mapping.object()["id"] = sourceMappingId;
    } else {
      mapping = lookup_hk_mapping(type, source_name);
    }
    if (body.at("sourceMapping").is_object()) mapping = merge_objects(mapping, body.at("sourceMapping"));
    if (!mapping.is_object())
      return Json::Object{{"unmapped", true}, {"type", type}, {"sourceName", source_name},
                          {"reason", "no registry mapping (declare healthkit:" + type + "[:<sourceName>])"}};

    if (!mapping.at("region").is_object())
      return Json::Object{{"unmapped", true}, {"type", type},
                          {"sourceName", source_name}, {"reason", "mapping is missing region.offset/region.length"}};

    const std::string sensor_id = derive_hk_sensor_id(type, source_name, mapping);
    const long ttl_ms  = mapping.at("ttlMs").is_number()
                           ? static_cast<long>(mapping.at("ttlMs").as_number()) : 3600000L;
    const std::string name = mapping.at("name").as_string("healthkit:" + type);

    Json::Object signal;
    signal["sensorId"] = sensor_id;
    signal["name"]     = name;
    signal["region"]   = mapping.at("region");
    signal["values"]   = body.at("values").is_array() ? body.at("values") : Json(Json::Array{body.at("value").as_number()});
    signal["active"]   = true;
    signal["ttlMs"]    = static_cast<double>(ttl_ms);
    signal["origin"]   = "healthkit";
    http::Response resp = ingest_signal(Json(signal));
    Json parsed = parse_json_or_null(resp.body);

    if (resp.status < 200 || resp.status >= 300)
      return Json::Object{{"unmapped", true}, {"type", type}, {"sourceName", source_name},
                          {"reason", parsed.at("error").as_string("ingest_signal failed")}};

    Json::Array val_arr;
    for (double v : values) val_arr.push_back(v);
    return Json::Object{
      {"resolved",        true},
      {"sensorId",        sensor_id},
      {"name",            name},
      {"type",            type},
      {"sourceName",      source_name},
      {"sourceMappingId", mapping.at("id").as_string()},
      {"region",          mapping.at("region")},
      {"values",          val_arr},
      {"ttlMs",           static_cast<double>(ttl_ms)},
      {"source",          parsed.at("source")},
    };
  }

  http::Response ingest_healthkit(const Json& body, const std::string& bearerToken = "") {
    if (!body.is_object()) return http::error_response("HealthKit ingest body must be a JSON object", 400);
    const std::string hkToken = body.at("bridgeToken").as_string(body.at("token").as_string());
    if (!healthKitBridgeToken.empty()
        && hkToken != healthKitBridgeToken && bearerToken != healthKitBridgeToken)
      return http::error_response("HealthKit bridge token rejected", 401);

    const std::string bridgeId = body.at("bridgeId").as_string(healthKitBridgeId);
    Json::Array resolved, unmapped;
    auto one = [&](const Json& sample) {
      const std::string type = sample.at("type").as_string(sample.at("sampleType").as_string());
      const std::string refusal = healthkit_scope_refusal(bridgeId, type);
      if (!refusal.empty()) {
        unmapped.push_back(Json::Object{{"unmapped", true}, {"type", type},
                                        {"sourceName", sample.at("sourceName").as_string()},
                                        {"reason", refusal}});
        return;
      }
      Json r = ingest_healthkit_one(sample);
      if (r.at("resolved").as_bool(false)) {
        std::lock_guard<std::mutex> lock(hkScopeMutex);
        hkScopes[bridgeId].sensorsByType[type].insert(r.at("sensorId").as_string());
        resolved.push_back(r);
      } else {
        unmapped.push_back(r);
      }
    };
    try {
      const Json& samples = body.at("samples");
      if (samples.is_array()) {
        for (const auto& sample : samples.array()) one(sample);
      } else {
        one(body);
      }
    } catch (const std::exception& e) {
      return http::error_response(e.what(), 400);
    }
    const std::string resyncId = body.at("resyncId").as_string();
    if (!resyncId.empty()) {
      std::lock_guard<std::mutex> lock(hkScopeMutex);
      for (auto& r : hkScopes[bridgeId].resyncRequests) {
        if (r.at("id").as_string() == resyncId && r.at("state").as_string() == "pending") {
          r.object()["state"] = "fulfilled";
          r.object()["fulfilledAt"] = static_cast<double>(now_ms());
        }
      }
    }

    const bool allResolved = unmapped.empty();
    const int  status      = allResolved ? 200 : (resolved.empty() ? 400 : 207);
    hub_broadcast(json::stringify(Json::Object{
      {"type",     "healthkit.ingest"},
      {"bridgeId", body.at("bridgeId").as_string(healthKitBridgeId)},
      {"samples",  static_cast<double>(resolved.size() + unmapped.size())},
      {"resolved", static_cast<double>(resolved.size())},
      {"unmapped", static_cast<double>(unmapped.size())},
      {"timestamp", static_cast<double>(now_ms())},
    }));
    Json::Object out{
      {"success",  allResolved},
      {"bridgeId", bridgeId},
      {"resolved", resolved},
      {"unmapped", unmapped},
    };
    if (!resyncId.empty()) out["resyncId"] = resyncId;
    return http::json_response(json::stringify(Json(out)), status);
  }

  Json::Object build_carekit_signal(const Json& body, const Json& mapping) const {
    const std::string bridgeId = body.at("bridgeId").as_string(careKitBridgeId);
    const std::string sampleType = body.at("sampleType").as_string(body.at("type").as_string("task-event"));
    std::string sensorId = body.at("sensorId").as_string(mapping.at("sensorId").as_string());
    if (sensorId.empty() && mapping.at("sensorIdTemplate").is_string()) {
      sensorId = mapping.at("sensorIdTemplate").as_string();
      sensorId = replace_all(sensorId, "{bridgeId}", source_id_part(bridgeId));
      sensorId = replace_all(sensorId, "{sampleType}", source_id_part(sampleType));
      sensorId = replace_all(sensorId, "{type}", source_id_part(sampleType));
      sensorId = replace_all(sensorId, "{taskId}", source_id_part(body.at("taskId").as_string(sampleType)));
      sensorId = replace_all(sensorId, "{carePlanId}", source_id_part(body.at("carePlanId").as_string("care-plan")));
    }
    if (sensorId.empty()) sensorId = "carekit." + source_id_part(sampleType);

    Json::Object signal;
    signal["sensorId"] = sensorId;
    signal["name"] = body.at("name").as_string(mapping.at("name").as_string("carekit:" + sampleType));
    if (mapping.at("region").is_object()) signal["region"] = mapping.at("region");
    if (body.at("region").is_object()) signal["region"] = body.at("region");
    if (body.at("values").is_array()) signal["values"] = body.at("values");
    else if (body.at("value").is_number()) signal["values"] = Json::Array{body.at("value").as_number()};
    else signal["values"] = Json::Array{};
    signal["active"] = body.at("active").as_bool(true);
    signal["ttlMs"] = body.at("ttlMs").is_number() ? body.at("ttlMs") : mapping.at("ttlMs").is_number() ? mapping.at("ttlMs") : Json(300000);
    signal["triggerPush"] = body.at("triggerPush").as_bool(false);
    signal["compactPush"] = body.at("compactPush").as_bool(true);
    signal["origin"] = "carekit";
    return signal;
  }

  Json ingest_carekit_one(const Json& body) {
    Json mapping = resolve_source_mapping_from_body(body, careKitDefaultSourceMappingId);
    Json::Object signal = build_carekit_signal(body, mapping);
    http::Response response = ingest_signal(Json(signal));
    Json parsed = parse_json_or_null(response.body);
    return Json::Object{
      {"success", response.status >= 200 && response.status < 300},
      {"status", static_cast<double>(response.status)},
      {"sampleType", body.at("sampleType").as_string(body.at("type").as_string())},
      {"taskId", body.at("taskId").as_string()},
      {"carePlanId", body.at("carePlanId").as_string()},
      {"sourceMappingId", mapping.at("id").as_string()},
      {"sensorId", signal["sensorId"]},
      {"result", parsed}
    };
  }

  http::Response ingest_carekit(const Json& body) {
    if (!body.is_object()) return http::error_response("CareKit ingest body must be a JSON object", 400);
    if (!careKitBridgeToken.empty() &&
        body.at("bridgeToken").as_string(body.at("token").as_string()) != careKitBridgeToken) {
      return http::error_response("CareKit bridge token rejected", 401);
    }

    Json::Array results;
    bool allOk = true;
    try {
      const Json& samples = body.at("samples");
      if (samples.is_array()) {
        for (const auto& sample : samples.array()) {
          Json merged = merge_objects(body, sample);
          if (merged.is_object()) {
            merged.object().erase("samples");
            merged.object().erase("bridgeToken");
          }
          Json result = ingest_carekit_one(merged);
          allOk = allOk && result.at("success").as_bool(false);
          results.push_back(result);
        }
      } else {
        Json result = ingest_carekit_one(body);
        allOk = result.at("success").as_bool(false);
        results.push_back(result);
      }
    } catch (const std::exception& e) {
      return http::error_response(e.what(), 400);
    }

    hub_broadcast(json::stringify(Json::Object{
      {"type", "carekit.ingest"},
      {"bridgeId", body.at("bridgeId").as_string(careKitBridgeId)},
      {"samples", static_cast<double>(results.size())},
      {"success", allOk},
      {"timestamp", static_cast<double>(now_ms())}
    }));

    return http::json_response(json::stringify(Json::Object{
      {"success", allOk},
      {"bridgeId", body.at("bridgeId").as_string(careKitBridgeId)},
      {"results", results}
    }), allOk ? 200 : 207);
  }

  // Narrow a step to the caller's requested subset, in place
  // (RealityEngine_CI#367).
  //
  // The Reality Engine applies the same selector to the step it builds, and
  // this must produce the identical payload: the acceptance criterion is
  // tri-runtime byte equivalence, and a caller cannot be expected to know
  // whether it reached the engine directly or through here. The predicates
  // below are `to_json(SimulationStep, ..., StepSelector)` in reality.cpp,
  // transcribed against parsed JSON rather than the typed step.
  //
  // Both sets are read from the UNFILTERED step — `selectedIds` from the full
  // machineResults, `keepResult`'s sequence test from the full mergeBatch —
  // so the order the fields are rewritten in cannot change the answer.
  static void apply_step_selector(Json& step, const Json& only) {
    if (!only.is_object() || !step.is_object()) return;
    const auto sequenceIds = json::to_strings(only.at("sequenceIds"));
    const auto machineNames = json::to_strings(only.at("machineNames"));
    // No early return for an `only` that names nothing. The selector is active
    // because it is *present*, and naming nothing then selects nothing — which
    // is what the Reality Engine does, and what keeps a selector built from an
    // empty list from silently widening to the universe. That is the same
    // unfalsifiability argument as the unknown-sequence-id case.
    const std::set<std::string> wantSeq(sequenceIds.begin(), sequenceIds.end());
    const std::set<std::string> wantName(machineNames.begin(), machineNames.end());

    const Json& results = step.at("machineResults");
    std::set<std::string> selectedIds;
    if (results.is_object()) {
      for (const auto& [id, mr] : results.object()) {
        if (wantName.count(mr.at("machineName").as_string()) > 0) selectedIds.insert(id);
      }
    }
    // Machines carrying a requested sequence id on an operation they actually
    // produced this step. Declared membership is not enough: a machine whose
    // sequence did not fire has no operation, and the engine keeps it out.
    std::set<std::string> sequenceIds_machines;
    const Json& batch = step.at("mergeBatch");
    if (batch.is_array()) {
      for (const auto& op : batch.array()) {
        for (const auto& sid : json::to_strings(op.at("sequenceIds"))) {
          if (wantSeq.count(sid) > 0) { sequenceIds_machines.insert(op.at("machineId").as_string()); break; }
        }
      }
    }
    const auto keepId = [&](const std::string& id) {
      return selectedIds.count(id) > 0 || sequenceIds_machines.count(id) > 0;
    };

    if (results.is_object()) {
      Json::Object kept;
      for (const auto& [id, mr] : results.object()) if (keepId(id)) kept[id] = mr;
      step.object()["machineResults"] = Json(std::move(kept));
    }
    if (batch.is_array()) {
      Json::Array kept;
      for (const auto& op : batch.array()) {
        bool want = selectedIds.count(op.at("machineId").as_string()) > 0;
        if (!want) {
          for (const auto& sid : json::to_strings(op.at("sequenceIds"))) {
            if (wantSeq.count(sid) > 0) { want = true; break; }
          }
        }
        if (want) kept.push_back(op);
      }
      step.object()["mergeBatch"] = Json(std::move(kept));
    }
    if (step.at("eventBus").is_array()) {
      Json::Array kept;
      for (const auto& w : step.at("eventBus").array()) {
        if (wantSeq.count(w.at("producerSequenceId").as_string()) > 0 ||
            selectedIds.count(w.at("producerMachineId").as_string()) > 0 ||
            selectedIds.count(w.at("subscriberMachineId").as_string()) > 0) kept.push_back(w);
      }
      step.object()["eventBus"] = Json(std::move(kept));
    }
    if (step.at("activeRegions").is_array()) {
      Json::Array kept;
      for (const auto& r : step.at("activeRegions").array()) {
        if (selectedIds.count(r.at("machineId").as_string()) > 0) kept.push_back(r);
      }
      step.object()["activeRegions"] = Json(std::move(kept));
    }
  }

  http::Response do_push(bool includeMachineResults = true, bool async = false,
                         const Json& only = Json()) {
    // Nothing is fetched before a push. It used to run the full corpus sync,
    // then a fetch of the whole machine catalog for trigger dispatch: 71 % of a
    // full-corpus push (RealityEngine_CPP#234). The merge entries now carry
    // what the fold needs, and dispatch fills its cache on demand (#972).
    bool expected = false;
    if (!pushInFlight.compare_exchange_strong(expected, true)) {
      {
        std::lock_guard<std::mutex> lock(pushQueueMutex);
        ++coalescedPushRequests;
      }
      return http::json_response(json::stringify(Json::Object{
        {"success", false},
        {"coalesced", true},
        {"step", nullptr},
        {"timestamp", static_cast<double>(now_ms())},
        {"globalStep", current_global_step()},
        {"error", "push already in progress"},
      }), 409);
    }

    auto job = std::make_unique<PushJob>();
    job->id = make_id("push");
    std::string jobId = job->id;
    job->includeMachineResults = includeMachineResults;
    job->only = only;
    auto promise = std::make_shared<std::promise<http::Response>>();
    if (!async) job->result = promise;
    auto future = promise->get_future();
    {
      std::lock_guard<std::mutex> lock(pushQueueMutex);
      if (pushQueue.size() >= pushQueueCapacity) {
        pushInFlight.store(false);
        return http::json_response(json::stringify(Json::Object{
          {"success", false},
          {"step", nullptr},
          {"timestamp", static_cast<double>(now_ms())},
          {"globalStep", current_global_step()},
          {"error", "push queue is full"},
        }), 429);
      }
      pushRecords[job->id] = {job->id, "queued", "{}", now_ms(), now_ms()};
      pushRecordOrder.push_back(job->id);
      trim_push_records();
      pushQueue.push_back(std::move(job));
    }
    pushQueueCondition.notify_one();
    if (async) {
      return http::json_response(json::stringify(Json::Object{
        {"success", true},
        {"accepted", true},
        {"jobId", jobId},
        {"statusEndpoint", "/api/push/" + jobId}
      }), 202);
    }
    return future.get();
  }

  http::Response read_push_job(const std::string& id) {
    std::lock_guard<std::mutex> lock(pushQueueMutex);
    auto it = pushRecords.find(id);
    if (it == pushRecords.end()) return http::error_response("Push job not found", 404);
    Json result = Json::Object{
      {"id", it->second.id},
      {"status", it->second.status},
      {"createdAt", static_cast<double>(it->second.createdAt)},
      {"updatedAt", static_cast<double>(it->second.updatedAt)}
    };
    if (it->second.status == "completed" || it->second.status == "failed") result.object()["result"] = json::parse(it->second.body);
    return ok(result);
  }

  std::vector<clone_composition::Allocation> clonePrevious;
  std::map<std::string,Json> cloneDefinitionCache;
  std::vector<clone_composition::Allocation> read_clones(bool definitions) {
    auto cs=clone_composition::allocations(json::parse(http::get(realityEngineUrl+"/api/engine/clones")));
    if(definitions) {
      std::set<std::string> live;
      for(const auto& c:cs)live.insert(c.key());
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        for(auto it=cloneDefinitionCache.begin();it!=cloneDefinitionCache.end();) {
          if(!live.count(it->first))it=cloneDefinitionCache.erase(it);else ++it;
        }
      }
      for(auto& c:cs) {
        bool cached=false;
        { std::lock_guard<std::mutex> lock(stateMutex);
          auto it=cloneDefinitionCache.find(c.key());
          if(it!=cloneDefinitionCache.end()){c.rules=it->second;cached=true;}
        }
        if(!cached) {
          auto data=json::parse(http::get(realityEngineUrl+"/api/machines/"+path_segment(c.id)+"/export"));
          clone_composition::rules(c,data.at("machine").is_object()?data.at("machine"):data);
          std::lock_guard<std::mutex> lock(stateMutex); cloneDefinitionCache[c.key()]=c.rules;
        }
      }
    }
    return cs;
  }
  void prepare_clones(const std::vector<clone_composition::Allocation>& cs){
    std::set<std::string> live,prior;for(const auto& c:cs)live.insert(c.key());for(const auto& c:clonePrevious)prior.insert(c.key());
    for(const auto& source:engine.get_sources())if(source.sensorId.rfind("clone-completion:",0)==0&&!live.count(source.sensorId.substr(17)))engine.remove_source(source.id);
    for(const auto& group:{clonePrevious,cs})for(const auto& c:group)if(!live.count(c.key())||!prior.count(c.key()))engine.clear_clone_block(c.block);
  }
  http::Response execute_push(bool includeMachineResults, const Json& only = Json()) {
    std::vector<clone_composition::Allocation> clones;
    try{clones=read_clones(true);}catch(const std::exception& e){return ok(Json::Object{{"success",false},{"step",nullptr},{"timestamp",static_cast<double>(now_ms())},{"globalStep",current_global_step()},{"error",e.what()}});}

    Vector vector;
    MatchAlgorithm matchAlgorithm;
    std::vector<isre::Winner> isreCells;
    Json isreFolds = Json::Array{};
    {
      std::lock_guard<std::mutex> lock(stateMutex);
      prepare_clones(clones);
      vector = engine.assemble_vector();
      // The push is the transition: record what this assembly resolved. A read
      // of /api/state assembles too, and must not count (§4.4b).
      engine.record_contention();
      matchAlgorithm = engine.matchAlgorithm;
      // The step's ISRE composition, taken from the assembly just resolved
      // (RealityEngine_CI#603); recorded once the RE answers with its clock.
      if (isreRecorder->controls().capture) {
        for (const auto& c : engine.composition())
          isreCells.push_back({c.cell, c.feedback, c.id, c.kind, c.origin, c.causedBy});
        isreFolds = engine.contention_json().at("folds");
      }
    }
    Json payload = Json::Object{
      {"vector", json::numbers(vector)},
      {"cloneGenerations", clone_composition::generations(clones)},
      {"matchAlgorithm", to_string(matchAlgorithm)},
      // No matchAlgorithmOverride. This sent one on EVERY push, which made each
      // element's declared comparatorType inoperative: an override outranks it
      // (reality.cpp, overrideType.value_or(elem.comparatorType.value_or(...))),
      // so a corpus element declaring `threshold` was matched with `gte`
      // instead, on every step, in normal operation.
      //
      // That is not a small difference. `threshold` asks "is the input within
      // t of this value"; `gte` asks "are the input and the value both above
      // t", which is true of almost everything. FallSensorMotionPreaggregator
      // declares two disjoint threshold windows -- |1.5-v|<=0.6 and
      // |3.5-v|<=0.6 -- and with the override both fired on an input of 1,
      // where only the first can match (RealityEngine_CI#201).
      //
      // matchAlgorithmOverride remains available to a caller that means it. It
      // is not something a transport layer applies by default.
      // Always true, regardless of what the caller asked to be *shown*.
      // machineResults is what aggregate_machine_outputs merges into the
      // perceptual space to form the next InputSpaceVector, so it is an input
      // to this engine's own state, not merely part of the reply.
      //
      // Forwarding the caller's flag here made a push with {"compact": true}
      // request no machineResults, leaving nothing to merge — so the machine
      // outputs never reached the next input vector and the trajectory differed
      // from the same push made non-compact. Scala always requested them and
      // aggregated; this runtime and LSP did not, so identical corpora diverged
      // at the first cell two machines' output regions disagreed about
      // (AgHarvestReadinessAssessor [3967:3971] vs AGX055 [3959:3971], cell
      // 3969 — RealityEngine_CI corpus parity sweep, 2026-08-19).
      //
      // Response verbosity must not change what the engine computes. The reply
      // is trimmed below instead.
      {"includeMachineResults", true},
      {"includePerceptualSpace", true},
    };
    // The caller's subset selector is deliberately NOT forwarded. It is applied
    // to the reply below instead, next to the includeMachineResults trim and
    // for the same reason (RealityEngine_CI#367).
    //
    // Forwarding it was wrong, and wrong in exactly the way the comment above
    // describes: the claim was that `only` narrows the observation fields while
    // machineResults "stays unconditional above". It does not.
    // `includeMachineResults` controls whether the RE emits the field;
    // `only` controls which entries go in it, and the RE's `keepResult`
    // filters it like everything else. So a forwarded selector handed this
    // engine a machineResults with one entry, and
    // `aggregate_machine_outputs` merged that one instead of the corpus's.
    //
    // Measured on the live universe, one push, 1338 machines resident:
    //
    //     no selector   machineResults=1338   feeding the aggregator: 408
    //     only=<name>   machineResults=1      feeding the aggregator:   0
    //
    // The next InputSpaceVector therefore depended on what the caller asked to
    // be *shown* — the same defect the `compact` flag caused before it, in the
    // same function, for the same reason. `dispatch_triggers_from_step` read
    // the filtered step too, so trigger dispatch moved with it.
    //
    // The RE->PE hop consequently stays proportional to the resident corpus.
    // That is the decided shape, not a gap: #367 narrows what a *caller* is
    // sent, and moving the aggregation into the RE to shrink this hop is
    // explicitly rejected on that issue.
    try {
      std::string raw = http::post_json(realityEngineUrl + "/api/perceive", json::stringify(payload));
      Json parsed = json::parse(raw);
      long long ts = now_ms();
      long long step = 0;
      // A re-deployment reports the redeployed machines in step["redeployed"];
      // keep the rest of the binding cache intact across resets and new loads.
      observe_corpus(parsed);
      // Step k has committed: the mutation Sources inject here, during the
      // fold, before ISRE(k+1) is presented (#972).
      inject_mutations();
      // The step's K-line facts go to the frame starter, off the push path (#972).
      enqueue_starter_step(parsed);
      // Built outside stateMutex: a fallback lookup may call the RE.
      auto osreFold = osre_fold_cells(parsed);
      {
        std::lock_guard<std::mutex> lock(stateMutex);
        engine.set_osre_fold(std::move(osreFold));
        if (parsed.at("perceptualSpace").is_array()) {
          auto ps = json::to_numbers(parsed.at("perceptualSpace"));
          ps = aggregator::aggregate_machine_outputs(std::move(ps), parsed.at("machineResults"));
          engine.update_from_perceptual_space(clone_composition::fold(std::move(ps),clones));
          clonePrevious=clones;
        }
        engine.advance();
        lastPushClock = participantClock.commit_step();  // a completed push is the PE's commit (#600)
        // The composition record: a stored message, a tick of its own, flushed
        // before the push is answered (#603).
        if (isreRecorder->controls().capture && parsed.at("clock").is_object()) {
          try {
            const Json pe = Json::Object{{"instance", participantClock.instance()},
                                         {"lamport", static_cast<double>(participantClock.send())}};
            isreRecorder->record(parsed.at("clock"), pe, isreCells, isreFolds);
          } catch (const std::exception& e) {
            std::cerr << "ISRE composition capture stopped: " << e.what() << "\n";
            isreRecorder->controls().capture = false;
          }
        }
        // The step itself, which already carries its own `timestamp`, so the
        // "when" this field used to hold is still readable as
        // `lastPush.timestamp`.
        lastPush = parsed;
        step = engine.globalStep;
      }
      // Semantic audit (SEMANTIC_AUDIT_CONTRACT.md): one re:PerceptionEvent
      // per active source region written this push, attributed to the
      // integration that feeds it and joined to the corpus ABox when the
      // source names a machine.
      {
        const auto& bases = semantics_bases();
        std::vector<SourceConfig> active;
        {
          std::lock_guard<std::mutex> lock(stateMutex);
          for (const auto& s : engine.get_sources()) {
            if (s.active) active.push_back(s);
          }
        }
        for (const auto& s : active) {
          const std::string integration = !s.origin.empty() ? s.origin
                                        : (!s.kind.empty() ? s.kind : "unattributed");
          record_perception_event(integration,
                                  !s.machineName.empty() && bases.count(s.machineName) > 0);
        }
      }
      Json dispatch = dispatch_triggers_from_step(parsed);
      // Trim the reply to what the caller asked for. Done after the state
      // update and the dispatch pass, so asking for less never changes what the
      // engine did — only what it reports.
      // Applied before the machineResults erase, because the selector is
      // defined in terms of that field: `selectedIds` resolves the caller's
      // machine *names* to this runtime's minted ids, and there is nowhere else
      // in the step those two are carried together.
      apply_step_selector(parsed, only);
      if (!includeMachineResults && parsed.is_object()) parsed.object().erase("machineResults");
      Json result = Json::Object{{"success", true}, {"step", parsed}, {"timestamp", static_cast<double>(ts)}, {"globalStep", static_cast<double>(step)}, {"error", nullptr}};
      if (dispatch.is_object()) result.object()["dispatch"] = dispatch;
      broadcast_state();
      broadcast_push_result(result);
      return ok(result);
    } catch (const std::exception& e) {
      Json result = Json::Object{{"success", false}, {"step", nullptr}, {"timestamp", static_cast<double>(now_ms())}, {"globalStep", current_global_step()}, {"error", e.what()}};
      broadcast_push_result(result);
      return ok(result);
    }
  }

  void push_worker_loop() {
    while (true) {
      std::unique_ptr<PushJob> job;
      {
        std::unique_lock<std::mutex> lock(pushQueueMutex);
        pushQueueCondition.wait(lock, [this]() { return stopPushWorker || !pushQueue.empty(); });
        if (stopPushWorker && pushQueue.empty()) return;
        job = std::move(pushQueue.front());
        pushQueue.pop_front();
      }

      try {
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          pushRecords[job->id].status = "running";
          pushRecords[job->id].updatedAt = now_ms();
        }
        auto response = execute_push(job->includeMachineResults, job->only);
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          auto& record = pushRecords[job->id];
          record.status = response.status >= 200 && response.status < 300 ? "completed" : "failed";
          record.body = response.body;
          record.updatedAt = now_ms();
        }
        if (job->result) job->result->set_value(response);
      } catch (const std::exception& e) {
        auto response = ok(Json::Object{
          {"success", false},
          {"step", nullptr},
          {"timestamp", static_cast<double>(now_ms())},
          {"globalStep", current_global_step()},
          {"error", e.what()},
        });
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          auto& record = pushRecords[job->id];
          record.status = "failed";
          record.body = response.body;
          record.updatedAt = now_ms();
        }
        if (job->result) job->result->set_value(response);
      } catch (...) {
        auto response = ok(Json::Object{
          {"success", false},
          {"step", nullptr},
          {"timestamp", static_cast<double>(now_ms())},
          {"globalStep", current_global_step()},
          {"error", "unknown push worker error"},
        });
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          auto& record = pushRecords[job->id];
          record.status = "failed";
          record.body = response.body;
          record.updatedAt = now_ms();
        }
        if (job->result) job->result->set_value(response);
      }

      while (true) {
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          if (coalescedPushRequests == 0) {
            pushInFlight.store(false);
            break;
          }
          coalescedPushRequests = 0;
        }
        try {
          execute_push(false);
        } catch (...) {
        }
        {
          std::lock_guard<std::mutex> lock(pushQueueMutex);
          coalescedPushRequests = 0;
          pushInFlight.store(false);
        }
        break;
      }
    }
  }

  // ── Semantic guardrail metrics (docs/PE_METRICS_CONTRACT.md) ─────────────
  // Counters are monotonic for the process lifetime and bumped where records
  // are created, so a ring-buffer eviction never loses a count.

  std::filesystem::path semantics_manifest_path() const {
    if (const char* explicitPath = std::getenv("SEMANTICS_MANIFEST")) {
      if (*explicitPath) return std::filesystem::path(explicitPath);
    }
    const char* machinesEnv = std::getenv("MACHINES_DIR");
    std::filesystem::path cursor = std::filesystem::absolute(
        machinesEnv && *machinesEnv ? machinesEnv : "../RealityEngine_Machines/machines");
    for (int i = 0; i < 6 && !cursor.empty(); ++i) {
      std::filesystem::path candidate = cursor / "semantics" / "abox-manifest.json";
      if (std::filesystem::exists(candidate)) return candidate;
      cursor = cursor.parent_path();
    }
    return {};
  }

  // machine name -> ABox base IRI, cached on the manifest's mtime.
  const std::map<std::string, std::string>& semantics_bases() const {
    std::lock_guard<std::mutex> lock(semanticsMutex);
    const auto path = semantics_manifest_path();
    if (path.empty() || !std::filesystem::exists(path)) {
      semanticsBases.clear();
      semanticsStamp = 0;
      return semanticsBases;
    }
    const auto stamp = static_cast<long long>(
        std::filesystem::last_write_time(path).time_since_epoch().count());
    if (stamp == semanticsStamp) return semanticsBases;
    semanticsBases.clear();
    semanticsStamp = stamp;
    try {
      std::ifstream in(path);
      std::ostringstream buffer;
      buffer << in.rdbuf();
      Json manifest = json::parse(buffer.str());
      for (const auto& [key, entry] : manifest.at("machines").object()) {
        (void)key;
        std::string iri = entry.at("iri").as_string();
        std::string name = entry.at("name").as_string();
        const auto hash = iri.find('#');
        if (!name.empty() && hash != std::string::npos) semanticsBases[name] = iri.substr(0, hash);
      }
    } catch (...) {
      semanticsBases.clear();
    }
    return semanticsBases;
  }

  static Json dispatch_semantics_unjoined() {
    return Json::Object{{"machineIri", Json(nullptr)}, {"sequenceIri", Json(nullptr)}, {"actionCode", Json(nullptr)}};
  }

  // The dispatch record's link to the corpus ABox. Same derivation in every
  // runtime (SURFACE_SPEC.md, Dispatch surface shapes): the base IRI is the
  // manifest entry for the machine's name; the sequence is governance's
  // sequenceId, else the sole contributing sequence; local names are
  // sanitised to [A-Za-z0-9_-]. Also feeds semantic_dispatch_records_*,
  // which were declared here and never incremented.
  Json dispatch_semantics(const std::string& machineName, const Json& governance,
                          const std::vector<std::string>& sequenceIds) {
    std::string base;
    {
      const auto& bases = semantics_bases();
      std::lock_guard<std::mutex> lock(semanticsMutex);
      auto it = bases.find(machineName);
      if (it != bases.end()) base = it->second;
      ++semanticDispatchTotal;
      if (!base.empty()) ++semanticDispatchJoined;
    }
    std::string sequence = governance.at("sequenceId").is_string() ? governance.at("sequenceId").as_string() : "";
    if (sequence.empty() && sequenceIds.size() == 1) sequence = sequenceIds.front();
    std::string local;
    for (char c : sequence) local += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
    const std::string action = governance.at("actionCode").is_string() ? governance.at("actionCode").as_string() : "";
    // Escalation guardrail, as in Scala and TypeScript: re:EscalationDetermination
    // requires RED. The axiom is open-world, so an unstated status is consistent
    // and counted apart from an explicit non-RED, which is a violation. The map
    // was declared and exported here but never written, so the Semantic
    // Guardrails escalation panels could not see this runtime.
    if (action == "emergency-dispatch" || action == "urgent-intervention") {
      const std::string rag = governance.at("ragStatusCode").is_string() ? governance.at("ragStatusCode").as_string() : "";
      std::lock_guard<std::mutex> lock(semanticsMutex);
      semanticEscalations[rag.empty() ? std::string("unstated") : rag] += 1;
    }
    return Json::Object{
      {"machineIri", base.empty() ? Json(nullptr) : Json(base + "#machine")},
      {"sequenceIri", base.empty() || sequence.empty() ? Json(nullptr) : Json(base + "#seq-" + (local.empty() ? std::string("unnamed") : local))},
      {"actionCode", action.empty() ? Json(nullptr) : Json(action)}
    };
  }

  void record_perception_event(const std::string& integration, bool joined) {
    std::lock_guard<std::mutex> lock(semanticsMutex);
    semanticEvents[integration] += 1;
    semanticEventsJoined[integration] += joined ? 1 : 0;
    if (++semanticAuditRecords > 1000) semanticAuditRecords = 1000;
  }

  static std::string metric_line(const std::string& name, const std::string& help,
                                 const std::string& kind,
                                 const std::vector<std::pair<std::string, std::string>>& labels,
                                 long long value) {
    std::vector<std::pair<std::string, std::string>> all = labels;
    all.emplace_back("runtime", "cpp");
    std::sort(all.begin(), all.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::ostringstream out;
    out << "# HELP " << name << ' ' << help << '\n'
        << "# TYPE " << name << ' ' << kind << '\n'
        << name << '{';
    for (size_t i = 0; i < all.size(); ++i) {
      if (i) out << ',';
      out << all[i].first << "=\"" << all[i].second << "\"";
    }
    out << "} " << value << '\n';
    return out.str();
  }

  std::string semantic_metrics_text(int sources, long long globalStep, int vectorSize,
                                    long long lastPushMs) const {
    const auto& bases = semantics_bases();
    std::lock_guard<std::mutex> lock(semanticsMutex);
    std::string out;
    out += metric_line("perception_engine_sources_total",
                       "Total sensor/test/simulated sources registered.", "gauge", {}, sources);
    out += metric_line("perception_engine_global_step",
                       "Engine globalStep counter (push count since start).", "gauge", {}, globalStep);
    out += metric_line("perception_engine_vector_size",
                       "Configured vector dimension.", "gauge", {}, vectorSize);
    out += metric_line("perception_engine_last_push_ms",
                       "Wall-clock timestamp of the last successful push (0 if never).", "gauge", {},
                       lastPushMs);
    out += metric_line("semantic_manifest_available",
                       "Corpus OWL semantics manifest resolved (1/0).", "gauge", {},
                       bases.empty() ? 0 : 1);
    out += metric_line("semantic_manifest_machines",
                       "Machines carrying a semantic identity in the manifest.", "gauge", {},
                       static_cast<long long>(bases.size()));
    out += metric_line("semantic_audit_buffer_records",
                       "re:PerceptionEvent records held in the audit ring buffer.", "gauge", {},
                       semanticAuditRecords);
    for (const auto& [integration, count] : semanticEvents) {
      out += metric_line("semantic_perception_events_total",
                         "re:PerceptionEvent records emitted, by originating integration.",
                         "counter", {{"integration", integration}}, count);
    }
    for (const auto& [integration, count] : semanticEventsJoined) {
      out += metric_line("semantic_perception_events_iri_joined_total",
                         "Perception events whose machine resolved to a corpus ABox IRI.",
                         "counter", {{"integration", integration}}, count);
    }
    out += metric_line("semantic_dispatch_records_total",
                       "Dispatch records created with a semantics link.", "counter", {},
                       semanticDispatchTotal);
    out += metric_line("semantic_dispatch_records_iri_joined_total",
                       "Dispatch records whose machine resolved to a corpus ABox IRI.", "counter", {},
                       semanticDispatchJoined);
    for (const auto& [rag, count] : semanticEscalations) {
      out += metric_line("semantic_escalation_dispatches_total",
                         "Escalation-class actions dispatched, by RAG status of the determination.",
                         "counter", {{"rag", rag}}, count);
    }
    return out;
  }

  // MQTT bridge block, PE_METRICS_CONTRACT.md "MQTT bridge": the names, HELP
  // text and order the TypeScript PE emits, so the Semantic Guardrails MQTT
  // panels read every runtime (RealityEngine_CPP#169). A disabled bridge emits
  // the two gauges at 0 and no counters, as there. Reads the bridge the same
  // unguarded way /api/mqtt/status does.
  std::string mqtt_metrics_text() const {
    std::string out;
    if (!mqttBridge) {
      out += metric_line("mqtt_bridge_enabled", "MQTT bridge is configured (1) or disabled (0).", "gauge", {}, 0);
      out += metric_line("mqtt_bridge_connected", "MQTT bridge is currently connected to the broker (1/0).", "gauge", {}, 0);
      return out;
    }
    const auto s = mqttBridge->stats();
    auto n = [](uint64_t v) { return static_cast<long long>(v); };
    out += metric_line("mqtt_bridge_enabled", "MQTT bridge is configured (1) or disabled (0).", "gauge", {}, 1);
    out += metric_line("mqtt_bridge_connected", "MQTT bridge is currently connected to the broker (1/0).", "gauge", {},
                       mqttBridge->is_connected() ? 1 : 0);
    out += metric_line("mqtt_messages_received_total", "Total MQTT PUBLISH messages received.", "counter", {},
                       n(s.messagesReceived));
    out += metric_line("mqtt_messages_mapped_total", "Total messages successfully mapped to a region.", "counter", {},
                       n(s.messagesMapped));
    out += metric_line("mqtt_messages_rejected_total", "Total messages rejected by mapping/normalize.", "counter", {},
                       n(s.messagesRejected));
    out += metric_line("mqtt_messages_unmatched_total", "Total messages whose topic matched no rule.", "counter", {},
                       n(s.messagesUnmatched));
    out += metric_line("mqtt_pushes_triggered_total", "Total perceive pushes triggered by MQTT ingest.", "counter", {},
                       n(s.pushesTriggered));
    out += metric_line("mqtt_mappings_loaded", "Number of mapping rules in the registry.", "gauge", {},
                       static_cast<long long>(mqttBridge->registry().size()));
    return out;
  }

  // std::map keeps label values sorted ascending, as the contract requires.
  mutable std::mutex semanticsMutex;
  mutable std::map<std::string, std::string> semanticsBases;
  mutable long long semanticsStamp = 0;
  std::map<std::string, long long> semanticEvents;
  std::map<std::string, long long> semanticEventsJoined;
  std::map<std::string, long long> semanticEscalations;
  long long semanticDispatchTotal = 0;
  long long semanticDispatchJoined = 0;
  long long semanticAuditRecords = 0;

  Json current_global_step() const {
    std::lock_guard<std::mutex> lock(stateMutex);
    return static_cast<double>(engine.globalStep);
  }

  Json current_state_json() const {
    std::lock_guard<std::mutex> lock(stateMutex);
    return engine.state_json(lastPush, autoRunning, autoIntervalMs);
  }

  std::string state_update_message() const {
    return json::stringify(Json::Object{{"type", "state-update"}, {"state", current_state_json()}});
  }

  bool has_subscribers() const {
    return (wsHub && wsHub->has_subscribers()) || (sseHub && sseHub->has_subscribers());
  }

  void hub_broadcast(const std::string& text) const {
    wsHub->broadcast(text);
    if (sseHub) sseHub->broadcast(text);
  }

  void broadcast_state() const {
    if (!has_subscribers()) return;
    hub_broadcast(state_update_message());
  }

  void broadcast_push_result(const Json& result) const {
    if (!has_subscribers()) return;
    Json::Object message{{"type", "push-result"}};
    if (result.is_object()) {
      for (const auto& [key, value] : result.object()) message[key] = value;
    }
    hub_broadcast(json::stringify(message));
  }

  void trim_push_records() {
    while (pushRecordOrder.size() > pushRecordCapacity) {
      pushRecords.erase(pushRecordOrder.front());
      pushRecordOrder.pop_front();
    }
  }

  void trim_dispatch_records() {
    while (dispatchRecordOrder.size() > dispatchRecordCapacity) {
      dispatchRecords.erase(dispatchRecordOrder.front());
      dispatchRecordOrder.pop_front();
    }
  }

  // The OSRE cells this push produced: every cell of every mergeBatch output
  // region, mapped to the writing machine's declared outputMergeTransformation
  // (default "or"). Where several machines' outputs cover one cell, the first
  // by machine NAME decides — ids are minted per runtime, so id order would
  // differ between runtimes (ARBITER_CONTRACT.md §4.4b).
  std::map<int, OsreFoldCell> osre_fold_cells(const Json& step) {
    std::map<int, std::pair<std::string, std::string>> byCell;  // cell -> (name, transformation)
    const Json& batch = step.at("mergeBatch");
    if (!batch.is_array()) return {};
    for (const auto& op : batch.array()) {
      const std::string machineId = op.at("machineId").as_string();
      const Json& region = op.at("region");
      if (machineId.empty() || !region.is_object()) continue;
      std::string name = op.at("machineName").as_string(machineId);
      // The entry carries the transformation its fold applied (SURFACE_SPEC
      // 1.3.0). An RE that predates it is read through the binding cache.
      std::string transformation = op.at("outputMergeTransformation").as_string("");
      if (transformation.empty()) {
        Json machine = lookup_machine(machineId);
        transformation = machine.is_object() ? machine.at("outputMergeTransformation").as_string("or") : "or";
      }
      const int offset = static_cast<int>(region.at("offset").as_number(-1));
      const int length = static_cast<int>(region.at("length").as_number(0));
      for (int c = offset; c >= 0 && c < offset + length; ++c) {
        auto found = byCell.find(c);
        if (found == byCell.end() || name < found->second.first) byCell[c] = {name, transformation};
      }
    }
    std::map<int, OsreFoldCell> cells;
    for (auto& [cell, entry] : byCell) cells[cell] = OsreFoldCell{entry.first, entry.second};
    return cells;
  }

  // ── The frame starter (SURFACE_SPEC "Frame starter"; CONTINUATIONS_APPROVAL_CHAIN
  // "Frames started by a Perception Engine"; RealityEngine_CI#972, C2) ─────
  // The PE instigates and the lifecycle governs. A starter reads each step's
  // K-line delta and merge entries and, off the push path, in step order:
  //   - opens a frame per opened K-line (POST {lifecycle}/klines/frames);
  //   - on a governed firing, records it and resumes k0;
  //   - closes the frame when the K-line closes.
  // self holds its instance's sole-use key, oracle the shared key; a delegate
  // holds none and sends the same facts to its oracle (POST {oracle
  // PE}/api/frames/requests), which records a concurrence or a divergence.
  // A sandbox replica (PE_SANDBOX=1) accepts only off.
  std::mutex starterMutex;
  std::condition_variable starterWake;
  std::deque<Json> starterQueue;
  std::thread starterThread;
  bool starterRunning = false;
  bool starterStop = false;
  std::string frameStarter = "off", frameOracle;
  // Which K-lines are framed (owner, 2026-12-04): none by default. A K-line is
  // framed when, at its open, its focal machine (and sequence, when one is
  // named) is selected; it keeps its frame to its close whatever the selection
  // does after. Set at runtime (PATCH /api/config frameSelect) or at boot
  // (PE_FRAME_SELECT, the same JSON).
  std::vector<std::pair<std::string, std::string>> frameSelect;  // (machine, sequence or "" for any)
  std::set<std::string> delegatedKlines;                          // a delegate's selected K-lines, open
  std::map<std::string, std::string> klineFrames;    // kline id -> frame id (this PE's)
  // frame id -> the key that opened it: a frame is followed to its close with
  // it, whatever the role or the selection does after (owner, 2026-12-04).
  std::map<std::string, std::string> frameKeys;
  bool starterBusy = false;                          // a step is in progress
  std::map<std::string, std::string> keyFrames;      // shared key -> frame id (an oracle's)
  std::map<std::string, std::string> machineIds;     // machine name -> id, from the RE
  std::vector<Json> pendingRequests;                 // delegate requests for keys not opened yet
  std::deque<Json> lastStarts;
  long framesStarted = 0, firingsResumed = 0, framesClosed = 0, concurrences = 0, divergences = 0, undelivered = 0, starterErrors = 0;

  static std::string secrets_dir() {
    if (const char* d = std::getenv("RE_SECRETS_DIR"); d && *d) return std::string(d) + "/RealityEngine_CI";
    const char* home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/.reality-engine/secrets/RealityEngine_CI";
  }
  static std::string read_key(const std::string& name) {
    std::ifstream in(secrets_dir() + "/" + name);
    std::string key;
    std::getline(in, key);
    while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
    return key;
  }
  static bool sandbox_replica() {
    const char* v = std::getenv("PE_SANDBOX");
    return v && (std::string(v) == "1" || std::string(v) == "true");
  }
  // LIFECYCLE_URL, else the address startUniverse.sh --assets writes beside
  // the keys (lifecycle-starter.url), read at use: the stack starts after the PEs.
  static std::string lifecycle_url() {
    const char* v = std::getenv("LIFECYCLE_URL");
    std::string url = v && *v ? v : read_key("lifecycle-starter.url");
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
  }

  // Validates and applies a frameStarter / frameOracle change; the refusal's
  // status and message, or nothing.
  std::optional<std::pair<int, std::string>> set_frame_starter(const Json& starter, const Json& oracle) {
    std::lock_guard<std::mutex> lock(starterMutex);
    std::string role = starter.is_string() ? starter.as_string() : frameStarter;
    std::string oracleId = oracle.is_string() ? oracle.as_string() : (oracle.is_null() && starter.is_string() && role != "delegate" ? "" : frameOracle);
    if (!starter.is_null() && !starter.is_string()) return std::make_pair(400, std::string("frameStarter requires a string"));
    if (role != "off" && role != "self" && role != "oracle" && role != "delegate")
      return std::make_pair(400, std::string("frameStarter must be off, self, oracle or delegate"));
    if (sandbox_replica() && role != "off") return std::make_pair(409, std::string("a sandbox replica starts no frames"));
    if (role == "delegate" && oracleId.empty()) return std::make_pair(409, std::string("a delegate needs frameOracle"));
    if (role == "oracle" && read_key("lifecycle-starter-shared.token").empty())
      return std::make_pair(409, std::string("frameStarter oracle requires its key"));
    if (role == "self") {
      const std::string uuid = instance_uuid_of_re();
      if (uuid.empty() || read_key("lifecycle-starter-" + uuid + ".token").empty())
        return std::make_pair(409, std::string("frameStarter self requires its key"));
    }
    frameStarter = role;
    frameOracle = role == "delegate" ? oracleId : "";
    if (role != "off" && !starterRunning) {
      starterThread = std::thread([this] { starter_loop(); });
      starterThread.detach();
      starterRunning = true;
    }
    return std::nullopt;
  }

  // The RE's instance UUID: the K-lines' instance, which a sole-use key is bound to.
  std::string reInstance;
  std::string instance_uuid_of_re() {
    if (!reInstance.empty()) return reInstance;
    try {
      Json clock = json::parse(http::get(realityEngineUrl + "/api/engine/clock"));
      reInstance = clock.at("instance").as_string();
    } catch (...) {}
    return reInstance;
  }

  // A frameSelect value: an array of {machine, sequence?}; nothing when malformed.
  static std::optional<std::vector<std::pair<std::string, std::string>>> parse_frame_select(const Json& v) {
    if (!v.is_array()) return std::nullopt;
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& e : v.array()) {
      if (!e.is_object() || !e.at("machine").is_string() || e.at("machine").as_string().empty()) return std::nullopt;
      if (!e.at("sequence").is_null() && !e.at("sequence").is_string()) return std::nullopt;
      out.emplace_back(e.at("machine").as_string(), e.at("sequence").is_string() ? e.at("sequence").as_string() : "");
    }
    return out;
  }
  Json frame_select_json() {  // under starterMutex
    Json::Array a;
    for (const auto& [m, q] : frameSelect)
      a.push_back(q.empty() ? Json(Json::Object{{"machine", m}}) : Json(Json::Object{{"machine", m}, {"sequence", q}}));
    return a;
  }
  bool selected(const std::string& machine, const std::string& sequence) {
    std::lock_guard<std::mutex> lock(starterMutex);
    for (const auto& [m, q] : frameSelect)
      if (m == machine && (q.empty() || q == sequence)) return true;
    return false;
  }

  void enqueue_starter_step(const Json& step) {
    std::lock_guard<std::mutex> lock(starterMutex);
    // Off with nothing open: nothing to follow. Frames still open are followed
    // to their close even after the starter is switched off.
    // Queued steps may still open frames, so a step is skipped only when
    // nothing is open and nothing is queued.
    if (frameStarter == "off" && klineFrames.empty() && delegatedKlines.empty() && starterQueue.empty() && !starterBusy) return;
    // The role, the oracle and which opened K-lines are selected are taken now,
    // at the step: a K-line's frame is decided at its open, whenever the queue
    // reaches it.
    Json::Array chosen;
    if (frameStarter != "off" && step.at("klines").is_object())
      for (const auto& o : step.at("klines").at("opened").array()) {
        const std::string m = o.at("focal").at("machine").as_string(""), q = o.at("focal").at("sequence").as_string("");
        for (const auto& [sm, sq] : frameSelect)
          if (sm == m && (sq.empty() || sq == q)) { chosen.push_back(o.at("id")); break; }
      }
    Json facts = Json::Object{{"stepNumber", step.at("stepNumber")}, {"corpus", step.at("corpus")},
                              {"klines", step.at("klines")}, {"mergeBatch", step.at("mergeBatch")},
                              {"role", frameStarter}, {"oracle", frameOracle}, {"selected", chosen}};
    starterQueue.push_back(std::move(facts));
    starterWake.notify_one();
  }

  void starter_loop() {
    for (;;) {
      Json step;
      {
        std::unique_lock<std::mutex> lock(starterMutex);
        starterWake.wait(lock, [this] { return starterStop || !starterQueue.empty(); });
        if (starterStop) return;
        step = std::move(starterQueue.front());
        starterQueue.pop_front();
        starterBusy = true;
      }
      try { starter_step(step); } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(starterMutex);
        ++starterErrors;
        std::cerr << "frame starter: " << e.what() << "\n";
      }
      std::lock_guard<std::mutex> lock(starterMutex);
      starterBusy = false;
    }
  }

  static std::string frame_key(const std::string& fingerprint, const std::string& machine, const std::string& sequence,
                               long step, const std::string& reason) {
    return kline::sha256_hex("re-frame-key/1\n" + fingerprint + "\n" + machine + "\n" + sequence + "\n" +
                             std::to_string(step) + "\n" + reason + "\n");
  }

  std::string machine_id_of(const std::string& name) {
    {
      std::lock_guard<std::mutex> lock(starterMutex);
      if (auto it = machineIds.find(name); it != machineIds.end()) return it->second;
    }
    std::string id;
    try {
      id = json::parse(http::get(realityEngineUrl + "/api/machines/" + path_segment(name) + "/prepared")).at("id").as_string();
    } catch (...) {}
    std::lock_guard<std::mutex> lock(starterMutex);
    if (!id.empty()) machineIds[name] = id;
    return id;
  }

  static int frame_starter_timeout_ms() {
    // Dedicated lifecycle timeout (SURFACE_SPEC "Frame starter", RealityEngine_LSP#275):
    // 120 s by default, matching all other voters without raising HTTP_CLIENT_TIMEOUT_MS.
    const char* raw = std::getenv("PE_FRAME_STARTER_TIMEOUT_SECONDS");
    int secs = 120;
    if (raw && *raw) {
      try {
        int parsed = std::stoi(raw);
        if (parsed > 0) secs = parsed;
      } catch (...) {}
    }
    return secs * 1000;
  }

  Json lifecycle(const std::string& method, const std::string& path, const Json& body, const std::string& key) {
    return json::parse(http::request_json(method, lifecycle_url() + path, json::stringify(body),
                                          {{"Authorization", "Bearer " + key}, {"Content-Type", "application/json"}},
                                          frame_starter_timeout_ms()));
  }

  void starter_step(const Json& step) {
    const std::string role = step.at("role").as_string("off"), oracleId = step.at("oracle").as_string("");
    std::set<std::string> chosen;
    for (const auto& id : step.at("selected").is_array() ? step.at("selected").array() : Json::Array{}) chosen.insert(id.as_string());
    if (!step.at("klines").is_object()) return;
    const std::string instance = instance_uuid_of_re();
    const std::string fingerprint = step.at("corpus").at("fingerprint").as_string();
    const std::string key = role == "oracle" ? read_key("lifecycle-starter-shared.token")
                          : role == "self" ? read_key("lifecycle-starter-" + instance + ".token") : std::string();
    const long stepNumber = static_cast<long>(step.at("stepNumber").as_number());
    for (const auto& o : step.at("klines").at("opened").array()) {
      if (role == "off") break;  // no new frame; open ones are still followed below
      const std::string machine = o.at("focal").at("machine").as_string();
      const std::string sequence = o.at("focal").at("sequence").as_string("");
      const std::string reason = o.at("open").at("reason").as_string("departure");
      const long openStep = static_cast<long>(o.at("open").at("step").as_number());
      const std::string fk = frame_key(fingerprint, machine, sequence, openStep, reason);
      if (!chosen.count(o.at("id").as_string())) continue;  // not framed unless selected at its open (frameSelect)
      Json kline = Json::Object{{"id", o.at("id")}, {"instance", instance},
                                {"focal", Json::Object{{"machine", machine}, {"machineId", machine_id_of(machine)}, {"sequence", sequence}}},
                                {"open", o.at("open")}, {"continues", o.at("continues")}};
      if (role == "delegate") {
        { std::lock_guard<std::mutex> lock(starterMutex); delegatedKlines.insert(o.at("id").as_string()); }
        delegate("opened", fk, kline, stepNumber, oracleId);
        continue;
      }
      Json f = lifecycle("POST", "/klines/frames", Json::Object{{"key", fk}, {"kline", kline}, {"corpus", step.at("corpus")}}, key);
      if (!f.at("frameId").is_string()) { std::lock_guard<std::mutex> lock(starterMutex); ++starterErrors; continue; }
      std::lock_guard<std::mutex> lock(starterMutex);
      klineFrames[o.at("id").as_string()] = f.at("frameId").as_string();
      frameKeys[f.at("frameId").as_string()] = key;
      if (role == "oracle") keyFrames[fk] = f.at("frameId").as_string();
      ++framesStarted;
      lastStarts.push_back(Json::Object{{"kline", o.at("id")}, {"key", fk}, {"frameId", f.at("frameId")}, {"step", static_cast<double>(stepNumber)}});
      while (lastStarts.size() > 64) lastStarts.pop_front();
    }
    if (role == "oracle") settle_pending();
    // A governed firing: each K-line that asserted it, once.
    for (const auto& op : step.at("mergeBatch").array()) {
      if (!op.at("governance").is_object()) continue;
      for (const auto& kid : op.at("klines").is_array() ? op.at("klines").array() : Json::Array{}) {
        bool delegated;
        { std::lock_guard<std::mutex> lock(starterMutex); delegated = delegatedKlines.count(kid.as_string()) > 0; }
        if (delegated) {
          if (role == "delegate") delegate("firing", "", Json::Object{{"id", kid}}, stepNumber, oracleId);
          continue;
        }
        std::string fid, fkey;
        {
          std::lock_guard<std::mutex> lock(starterMutex);
          auto it = klineFrames.find(kid.as_string());
          if (it == klineFrames.end()) continue;
          fid = it->second;
          fkey = frameKeys[fid];
        }
        Json fired = lifecycle("POST", "/klines/frames/" + fid + "/firings", Json::Object{{"step", static_cast<double>(stepNumber)}, {"op", op}}, fkey);
        if (!fired.at("revision").is_string()) {
          std::cerr << "frame starter: firing " << fid << " refused: " << json::stringify(fired).substr(0, 300) << "\n";
          std::lock_guard<std::mutex> lock(starterMutex);
          ++starterErrors;
          continue;
        }
        // k0 is resumed once, at the frame's first firing; later firings are recorded only.
        if (fired.at("frame").at("firings").as_number() != 1) continue;
        Json resumed = lifecycle("POST", "/frames/" + fid + "/continuations/k0/resume", Json::Object{{"generation", 1.0}}, fkey);
        if (!resumed.at("outcome").is_string())
          std::cerr << "frame starter: resume " << fid << " refused: " << json::stringify(resumed).substr(0, 300) << "\n";
        std::lock_guard<std::mutex> lock(starterMutex);
        if (resumed.at("outcome").is_string()) ++firingsResumed; else ++starterErrors;
      }
    }
    for (const auto& c : step.at("klines").at("closed").array()) {
      {
        std::lock_guard<std::mutex> lock(starterMutex);
        if (delegatedKlines.erase(c.at("id").as_string()) > 0) continue;
      }
      std::string fid, fkey;
      {
        std::lock_guard<std::mutex> lock(starterMutex);
        auto it = klineFrames.find(c.at("id").as_string());
        if (it == klineFrames.end()) continue;
        fid = it->second;
        klineFrames.erase(it);
        fkey = frameKeys[fid];
        frameKeys.erase(fid);
      }
      Json body = Json::Object{{"outcome", c.at("outcome")}, {"reason", c.at("reason")}, {"step", c.at("close").at("step")},
                               {"difference", c.at("difference")}, {"subsumedBy", c.at("subsumedBy")}};
      Json closed = lifecycle("POST", "/klines/frames/" + fid + "/close", body, fkey);
      if (!closed.at("outcome").is_string())
        std::cerr << "frame starter: close " << fid << " refused: " << json::stringify(closed).substr(0, 300) << "\n";
      std::lock_guard<std::mutex> lock(starterMutex);
      if (closed.at("outcome").is_string()) ++framesClosed; else ++starterErrors;
    }
  }

  // A delegate's request to its oracle's PE, resolved through the instance registry.
  void delegate(const std::string& event, const std::string& fk, const Json& kline, long stepNumber, const std::string& oracleId) {
    std::string oracleUrl;
    try {
      const char* reg = std::getenv("RE_REGISTRY_URL");
      Json registry = json::parse(http::get(reg ? reg : ""));
      for (const auto& i : registry.at("instances").array())
        if (i.at("id").as_string() == oracleId) oracleUrl = i.at("pe_url").as_string();
    } catch (...) {}
    try {
      if (oracleUrl.empty()) throw std::runtime_error("oracle " + oracleId + " is not in the instance registry");
      http::post_json(oracleUrl + "/api/frames/requests",
                      json::stringify(Json::Object{{"key", fk}, {"kline", kline.at("id")}, {"instance", instance_uuid_of_re()},
                                                   {"machine", kline.at("focal").at("machine")}, {"sequence", kline.at("focal").at("sequence")},
                                                   {"step", static_cast<double>(stepNumber)}, {"event", event}}));
    } catch (...) {
      // Fail closed: recorded as undelivered, and nothing is started.
      std::lock_guard<std::mutex> lock(starterMutex);
      ++undelivered;
    }
  }

  // POST /api/frames/requests, on an oracle.
  std::pair<int, Json> frame_request(const Json& body) {
    std::string fid;
    // A K-line outside this oracle's own selection is untracked here: answered
    // at once, never held as pending.
    if (body.at("event").as_string() == "opened" && body.at("machine").is_string() &&
        !selected(body.at("machine").as_string(), body.at("sequence").as_string("")))
      return {200, Json::Object{{"success", true}, {"frame", nullptr}, {"verdict", "untracked"}}};
    {
      std::lock_guard<std::mutex> lock(starterMutex);
      if (frameStarter != "oracle") return {409, Json::Object{{"error", "this PE is not an oracle"}}};
      if (body.at("event").as_string() != "opened") return {200, Json::Object{{"success", true}, {"frame", nullptr}, {"verdict", "pending"}}};
      auto it = keyFrames.find(body.at("key").as_string());
      if (it == keyFrames.end()) {
        pendingRequests.push_back(body);
        return {200, Json::Object{{"success", true}, {"frame", nullptr}, {"verdict", "pending"}}};
      }
      fid = it->second;
    }
    return {200, record_concurrence(fid, body)};
  }

  Json record_concurrence(const std::string& fid, const Json& body) {
    Json r = lifecycle("POST", "/frames/" + fid + "/concurrences",
                       Json::Object{{"instance", body.at("instance")}, {"kline", body.at("kline")}, {"key", body.at("key")}},
                       read_key("lifecycle-starter-shared.token"));
    const std::string verdict = r.at("verdict").as_string("pending");
    std::lock_guard<std::mutex> lock(starterMutex);
    if (verdict == "concurrence") ++concurrences;
    if (verdict == "divergence") ++divergences;
    return Json::Object{{"success", true}, {"frame", fid}, {"verdict", verdict}};
  }

  // Pending delegate requests whose key the oracle has now opened.
  void settle_pending() {
    std::vector<std::pair<std::string, Json>> ready;
    {
      std::lock_guard<std::mutex> lock(starterMutex);
      std::vector<Json> keep;
      for (auto& p : pendingRequests) {
        auto it = keyFrames.find(p.at("key").as_string());
        if (it != keyFrames.end()) ready.emplace_back(it->second, p); else keep.push_back(p);
      }
      pendingRequests = std::move(keep);
    }
    for (auto& [fid, p] : ready) record_concurrence(fid, p);
  }

  Json frames_started_json() {
    std::lock_guard<std::mutex> lock(starterMutex);
    Json::Array last(lastStarts.begin(), lastStarts.end());
    return Json::Object{{"role", frameStarter}, {"oracle", frameOracle.empty() ? Json(nullptr) : Json(frameOracle)},
                        {"select", frame_select_json()},
                        {"started", static_cast<double>(framesStarted)}, {"resumed", static_cast<double>(firingsResumed)},
                        {"closed", static_cast<double>(framesClosed)}, {"concurrences", static_cast<double>(concurrences)},
                        {"divergences", static_cast<double>(divergences)}, {"undelivered", static_cast<double>(undelivered)},
                        {"pending", static_cast<double>(pendingRequests.size())}, {"errors", static_cast<double>(starterErrors)},
                        {"queued", static_cast<double>(starterQueue.size() + (starterBusy ? 1 : 0))},
                        {"open", static_cast<double>(klineFrames.size())},
                        {"last", last}};
  }

  // ── The mutation Source (SURFACE_SPEC "Re-deployment", #972) ──────────────
  struct MutationSource {
    std::string id;
    std::string machineId;
    int cell = -1;
    std::vector<std::string> queue;  // prepared digests, in acceptance order
    bool presenting = false;         // its 1.0 is in the ISRE being presented
    long swapsRefused = 0;
  };
  std::mutex mutationMutex;
  std::map<std::string, MutationSource> mutationSources;  // by machine name

  // A refusal the RE answered, with the status its message names (the client
  // returns bodies, not statuses).
  static int re_refusal_status(const Json& answer) {
    const std::string e = answer.at("error").as_string();
    if (e == "Machine not found") return 404;
    if (e.rfind("a clone", 0) == 0 || e.rfind("no prepared form", 0) == 0) return 409;
    if (e.find("not disjoint") != std::string::npos || e.find("keeps the machine's name") != std::string::npos) return 422;
    return 400;
  }

  static std::string url_decoded(const std::string& raw) {
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '%' && i + 2 < raw.size() && std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
          std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
        out += static_cast<char>(std::stoi(raw.substr(i + 1, 2), nullptr, 16));
        i += 2;
      } else {
        out += raw[i];
      }
    }
    return out;
  }

  // Runs once per push, after the RE answered step k and before ISRE(k+1) is
  // presented by the next push:
  //  1. a Source that presented in the step just answered withdraws (write
  //     once, never 0.0: the machine's clearer ends the notice);
  //  2. each Source with prepared digests asks its RE to swap them in, in
  //     acceptance order, drops its machine's binding cache entry, and
  //     presents 1.0 on its notification cell in the next ISRE.
  void inject_mutations() {
    std::vector<std::pair<std::string, MutationSource>> work;
    {
      std::lock_guard<std::mutex> lock(mutationMutex);
      for (auto& [name, src] : mutationSources) {
        if (src.presenting) {
          std::lock_guard<std::mutex> sl(stateMutex);
          engine.remove_source(src.id);
          src.presenting = false;
        }
        if (!src.queue.empty()) work.emplace_back(name, src);
        src.queue.clear();
      }
    }
    for (auto& [name, src] : work) {
      bool swapped = false;
      long refused = 0;
      for (const auto& digest : src.queue) {
        try {
          Json answer = json::parse(http::post_json(realityEngineUrl + "/api/machines/" + path_segment(name) + "/swap",
                                                    json::stringify(Json::Object{{"digest", digest}})));
          if (answer.at("success").as_bool(false)) swapped = true;
          else ++refused;
        } catch (...) {
          ++refused;
        }
      }
      if (swapped) {
        std::lock_guard<std::mutex> lock(bindingCacheMutex);
        bindingCache.erase(src.machineId);
      }
      std::lock_guard<std::mutex> lock(mutationMutex);
      MutationSource& live = mutationSources[name];
      live.swapsRefused += refused;
      if (!swapped) continue;
      SourceConfig s;
      s.kind = "sensor";
      s.id = live.id;
      s.name = "mutation: " + name;
      s.region = RegionMapping{live.cell, 1};
      s.sensorId = live.id;
      s.lastValue = Vector{1.0};
      s.lastUpdated = now_ms();
      s.ttlMs = 86400000;
      s.origin = "mutation";
      s.active = true;
      {
        std::lock_guard<std::mutex> sl(stateMutex);
        engine.remove_source(s.id);
        engine.add_source(s);
      }
      live.presenting = true;
    }
  }

  // One URL path segment, percent-encoded (RFC 3986 unreserved kept).
  static std::string path_segment(const std::string& raw) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : raw) {
      if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') out += static_cast<char>(c);
      else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
  }

  // The binding cache (option A, RealityEngine_CI#972): one entry per machine
  // that has needed one, filled by GET /api/machines/:id on the RE the first
  // time, never the corpus. Returns null when the fill fails.
  // ANSWERED, when given, says whether the RE answered (a 404 answers: the
  // machine is not held, a no-binding drop) or could not be asked (a cold one).
  Json lookup_machine(const std::string& machineId, bool* answered = nullptr) {
    if (answered) *answered = false;
    {
      std::lock_guard<std::mutex> lock(bindingCacheMutex);
      auto it = bindingCache.find(machineId);
      if (it != bindingCache.end()) { if (answered) *answered = true; return it->second; }
    }
    try {
      Json body = json::parse(http::get(realityEngineUrl + "/api/machines/" + path_segment(machineId)));
      if (answered) *answered = body.at("machine").is_object() || body.at("error").is_string();
      Json machine = body.at("machine");
      if (!machine.is_object()) return nullptr;
      std::lock_guard<std::mutex> lock(bindingCacheMutex);
      bindingCache[machineId] = machine;
      bindingCacheFilledAt = now_ms();
      return machine;
    } catch (...) {
      return nullptr;
    }
  }

  // Keep the binding cache until invalidated per machine (mutation swap or
  // step.redeployed notice from the RE).
  void observe_corpus(const Json& step) {
    const Json& redeployed = step.at("redeployed");
    if (!redeployed.is_array() || redeployed.array().empty()) return;
    std::set<std::string> names;
    for (const auto& entry : redeployed.array()) {
      const std::string name = entry.at("machine").as_string("");
      if (!name.empty()) names.insert(name);
    }
    if (names.empty()) return;
    std::lock_guard<std::mutex> lock(bindingCacheMutex);
    for (auto it = bindingCache.begin(); it != bindingCache.end(); ) {
      const std::string cachedName = it->second.at("name").as_string("");
      if (names.count(it->first) || (!cachedName.empty() && names.count(cachedName))) {
        it = bindingCache.erase(it);
      } else {
        ++it;
      }
    }
  }

  Json::Array copy_string_array(const Json& value) const {
    Json::Array out;
    if (!value.is_array()) return out;
    for (const auto& item : value.array()) {
      if (item.is_string()) out.emplace_back(item.as_string());
    }
    return out;
  }

  std::string select_agent_action(const Json::Array& actions, const Json& values) const {
    if (actions.empty()) return "";
    if (values.is_array()) {
      for (size_t i = 0; i < values.array().size(); ++i) {
        if (values.array()[i].as_number() != 0.0 && i < actions.size()) {
          return actions[i].as_string();
        }
      }
    }
    return actions.front().as_string();
  }

  DispatchBinding dispatch_binding_from_metadata(const Json& metadata, const Json& values = nullptr) const {
    DispatchBinding binding;
    const Json& agentBinding = metadata.at("agentBinding");
    if (agentBinding.is_object()) {
      binding.agent = agentBinding.at("agent").as_string(metadata.at("dispatchableAgent").as_string());
      binding.trigger = agentBinding.at("trigger").as_string(metadata.at("aiTrigger").as_string());
      binding.autonomyMode = agentBinding.at("mode").as_string();
      binding.actions = copy_string_array(agentBinding.at("allowedActions"));
      if (binding.actions.empty()) binding.actions = copy_string_array(metadata.at("agentActions"));
      binding.writeBack = agentBinding.at("writeBack").is_null() ? Json(nullptr) : agentBinding.at("writeBack");
    } else {
      binding.agent = metadata.at("dispatchableAgent").as_string();
      binding.trigger = metadata.at("aiTrigger").as_string();
      binding.actions = copy_string_array(metadata.at("agentActions"));
    }
    binding.action = select_agent_action(binding.actions, values);
    return binding;
  }

  std::string asserted_label(const Json& values) const {
    if (!values.is_array()) return "";
    std::vector<std::string> labels;
    for (size_t i = 0; i < values.array().size(); ++i) {
      if (values.array()[i].as_number() != 0.0) labels.push_back("cell_" + std::to_string(i));
    }
    if (labels.empty()) return "none";
    std::ostringstream out;
    for (size_t i = 0; i < labels.size(); ++i) {
      if (i) out << "+";
      out << labels[i];
    }
    return out.str();
  }

  Json build_trigger_envelope(const Json& op, const Json& machine, const std::string& envelopeId, const std::string& correlationId) const {
    const Json& md = machine.at("metadata");
    const Json& governance = op.at("governance");
    const Json& triggerConfig = md.at("triggerConfig");
    const Json& triggerDispatch = triggerConfig.at("dispatch");
    DispatchBinding binding = dispatch_binding_from_metadata(md, op.at("values"));
    Json::Array semantics;
    const Json& values = op.at("values");
    if (values.is_array()) {
      for (size_t i = 0; i < values.array().size(); ++i) {
        semantics.push_back(Json::Object{
          {"index", static_cast<double>(i)},
          {"label", "cell_" + std::to_string(i)}
        });
      }
    }

    Json::Object outputMapping;
    outputMapping["output"] = op.at("region");
    Json::Object dispatch{
      {"processId", triggerConfig.at("processId").as_string()},
      {"processName", triggerConfig.at("processName").as_string()},
      {"agent", binding.agent},
      {"action", binding.action},
      {"agentActionsCatalog", binding.actions},
      {"trigger", binding.trigger},
      {"autonomyMode", binding.autonomyMode},
      {"writeBack", binding.writeBack},
      {"endpoint", Json::Object{
        {"kind", triggerDispatchMode},
        {"url", triggerDispatchMode == "graphql"
          ? triggerConfig.at("endpoint").as_string(triggerGraphQLEndpoint)
          : ""},
        {"mutation", triggerDispatchMode == "graphql"
          ? triggerDispatch.at("mutation").as_string("updateProcessState")
          : ""},
        {"schemaRef", triggerDispatchMode == "graphql"
          ? triggerDispatch.at("schemaRef").as_string("localAIStack/services/api/routers/graphql_endpoint.py")
          : ""}
      }}
    };

    return Json::Object{
      {"schemaVersion", "1.0.0"},
      {"envelopeType", "ces.terminal.event"},
      {"envelopeId", envelopeId},
      {"correlationId", correlationId},
      {"emittedAtMs", static_cast<double>(now_ms())},
      {"source", Json::Object{
        {"engine", "PE"},
        {"observedEngine", "RE"},
        {"endpoint", realityEngineUrl}
      }},
      {"ces", Json::Object{
        {"machineId", op.at("machineId").as_string()},
        {"machineName", machine.at("name").as_string(op.at("machineId").as_string())},
        {"machineCode", md.at("machineCode").as_string()},
        // The contributing set, not a scalar. `outputIndex` went with the
        // per-firing merge entry it indexed: one operation now covers the
        // machine's whole output region (FOLD_PLACEMENT.md 1, 7).
        {"sequenceIds", op.at("sequenceIds").is_array() ? op.at("sequenceIds") : Json::Array{}},
        {"stepNumber", 0},
        {"perceptualMapping", outputMapping},
        {"provenance", op.at("provenance").is_array() ? op.at("provenance") : Json::Array{}},
        {"deprecation", op.at("deprecation").is_null() ? Json(nullptr) : op.at("deprecation")}
      }},
      {"outputVector", Json::Object{
        {"values", values.is_array() ? values : Json::Array{}},
        {"encoding", "vector"},
        {"semantics", semantics},
        {"assertedLabel", asserted_label(values)}
      }},
      {"projection", Json(nullptr)},
      {"governance", governance.is_object() ? governance : Json(nullptr)},
      {"dispatch", dispatch}
    };
  }

  TriggerDispatchSummary dispatch_triggers(const Json& step) {
    TriggerDispatchSummary summary;
    if (!triggerDispatchEnabled) return summary;
    const Json& mergeBatch = step.at("mergeBatch");
    if (!mergeBatch.is_array()) return summary;

    for (const auto& op : mergeBatch.array()) {
      // A hold entry asserts nothing, so it dispatches nothing (1.6.3).
      if (op.at("hold").as_bool()) continue;
      ++summary.mergeOps;
      if (!op.at("governance").is_object()) {
        ++summary.droppedNoGovernance;
        continue;
      }
      std::string machineId = op.at("machineId").as_string();
      // Only a governed entry needs its machine, filled on demand.
      bool answered = false;
      const Json machine = lookup_machine(machineId, &answered);
      if (!machine.is_object()) {
        // A fill that failed says nothing about the machine's binding:
        // droppedCatalogCold (RealityEngine_LSP#63). The RE answering that it
        // holds no such machine is a no-binding drop (SURFACE_SPEC "Trigger
        // status").
        if (answered) ++summary.droppedNoDispatch;
        else ++summary.droppedCatalogCold;
        continue;
      }
      const Json& md = machine.at("metadata");
      DispatchBinding binding = dispatch_binding_from_metadata(md, op.at("values"));
      if (binding.agent.empty() || binding.trigger.empty()) {
        ++summary.droppedNoDispatch;
        continue;
      }

      const std::string envelopeId = make_id("trigger-envelope");
      const std::string correlationId = make_id("trigger-correlation");
      Json envelope = build_trigger_envelope(op, machine, envelopeId, correlationId);
      DispatchRecord record;
      record.id = make_id("dispatch");
      record.envelopeId = envelopeId;
      record.correlationId = correlationId;
      record.mode = triggerDispatchMode;
      // Dispatch is intentionally fire-and-record at this layer; external
      // provider completion returns later as ordinary PE source updates.
      record.status = "recorded";
      record.target = binding.agent;
      record.machineId = machineId;
      record.sequenceIds = json::to_strings(op.at("sequenceIds"));
      record.ragStatusCode = op.at("governance").at("ragStatusCode").as_string();
      record.processStatus = op.at("governance").at("processStatus").as_string();
      record.createdAt = now_ms();
      record.updatedAt = record.createdAt;
      record.attempts = 0;
      record.envelope = envelope;
      record.semantics = dispatch_semantics(machine.at("name").as_string(), op.at("governance"), record.sequenceIds);
      record.clock = event_clock_json(participantClock, participantClock.send());

      {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        dispatchRecords[record.id] = record;
        dispatchRecordOrder.push_back(record.id);
        ++triggerEnvelopesCreated;
        trim_dispatch_records();
      }
      ++summary.envelopesCreated;
      ++summary.dispatchRecordsCreated;

      hub_broadcast(json::stringify(Json::Object{
        {"type", "trigger.envelope.created"},
        {"envelopeId", envelopeId},
        {"correlationId", correlationId},
        {"dispatchId", record.id},
        {"target", binding.agent},
        {"mode", triggerDispatchMode}
      }));
    }
    return summary;
  }

  Json dispatch_triggers_from_step(const Json& step) {
    TriggerDispatchSummary s;
    try {
      s = dispatch_triggers(step);
    } catch (const std::exception& e) {
      ++s.errors;
      std::cerr << "trigger dispatch failed: " << e.what() << "\n";
    }
    {
      std::lock_guard<std::mutex> lock(dispatchMutex);
      triggerDroppedNoGovernance += static_cast<size_t>(s.droppedNoGovernance);
      triggerDroppedNoDispatch += static_cast<size_t>(s.droppedNoDispatch);
      triggerDroppedCatalogCold += static_cast<size_t>(s.droppedCatalogCold);
      triggerDispatchErrors += static_cast<size_t>(s.errors);
    }
    return Json::Object{
      {"enabled", triggerDispatchEnabled},
      {"mode", triggerDispatchMode},
      {"mergeOps", static_cast<double>(s.mergeOps)},
      {"envelopesCreated", static_cast<double>(s.envelopesCreated)},
      {"dispatchRecordsCreated", static_cast<double>(s.dispatchRecordsCreated)},
      {"droppedNoGovernance", static_cast<double>(s.droppedNoGovernance)},
      {"droppedNoDispatch", static_cast<double>(s.droppedNoDispatch)},
      {"errors", static_cast<double>(s.errors)}
    };
  }

  std::string realityEngineUrl;
  std::string localAIBaseUrl;
  std::string localAIMachinesDirectory;
  int listenPort_ = 5300;
  PerceptionEngine engine;
  mutable std::mutex stateMutex;
  mutable std::mutex bindingCacheMutex;
  std::map<std::string, Json> bindingCache;
  long long bindingCacheFilledAt = 0;
  mutable std::mutex integrationMutex;
  bool integrationRegistryLoaded = false;
  std::string integrationConfigPath;
  std::string integrationRegistryError;
  Json integrationConfig = Json::Object{};
  std::map<std::string, Json> sourceMappingRegistry;
  std::string ollamaBaseUrl = "http://localhost:11434";
  // Canonical default Ollama model, shared by every runtime so a
  // multi-engine universe answers from one model unless an operator says
  // otherwise. Override per engine with OLLAMA_MODEL. See
  // RealityEngine_CI/docs/OLLAMA_INTEGRATION.md.
  std::string ollamaModel = "nemotron-3-nano:4b-mlx";
  std::string ollamaCompletionSourceMappingId = "agent-completion-risk";
  // The OpenAI route speaks the Responses API to the engine's local LLM by
  // default, never a cloud provider (owner ruling 2026-11-01, SURFACE_SPEC.md
  // § Integrations; RealityEngine_CI#692): Ollama's OpenAI-compatible API and
  // the universe model. Empty until configured: it then defaults to the
  // Ollama base URL's /v1, so on the TLS lane it follows OLLAMA_BASE_URL to
  // Ollama's front rather than naming a plaintext URL of its own.
  std::string openaiBaseUrl;
  std::string openaiModel = "nemotron-3-nano:4b-mlx";
  std::string openaiCompletionSourceMappingId = "agent-completion-risk";
  std::string openaiApiKey;
  bool acpEnabled = true;
  std::string acpPlatform = "OpenClaw";
  std::string acpSurface = "xACP";
  std::string acpCommand = "openclaw acp";
  std::string acpGatewayUrl = "ws://127.0.0.1:18789";
  std::string acpSessionKey = "agent:main:main";
  std::string acpTargetAgent = "openclaw";
  std::string acpCompletionSourceMappingId = "acp-openclaw-completion";
  std::string healthKitBridgeId = "healthkit-ios-bridge";
  std::string healthKitDefaultSourceMappingId = "healthkit-activity";
  std::string healthKitBridgeToken;
  std::set<std::string> healthKitCertificateSources;  // HEALTHKIT_CLIENT_CERTIFICATE_REQUIRED
  std::string careKitBridgeId = "carekit-ios-bridge";
  std::string careKitDefaultSourceMappingId = "carekit-task";
  std::string careKitBridgeToken;
  std::atomic_bool pushInFlight{false};
  std::mutex pushQueueMutex;
  std::condition_variable pushQueueCondition;
  std::deque<std::unique_ptr<PushJob>> pushQueue;
  std::map<std::string, PushRecord> pushRecords;
  std::deque<std::string> pushRecordOrder;
  std::shared_ptr<http::Server::WebSocketHub> wsHub = std::make_shared<http::Server::WebSocketHub>();
  std::shared_ptr<http::Server::SseHub> sseHub = std::make_shared<http::Server::SseHub>();
  std::thread pushWorker;
  std::thread autoWorker;
  std::mutex autoMutex;
  std::condition_variable autoCv;
  bool stopAutoWorker = false;
  bool stopPushWorker = false;
  size_t coalescedPushRequests = 0;
  static constexpr size_t pushQueueCapacity = 1;
  static constexpr size_t pushRecordCapacity = 256;
  bool autoRunning = false;
  long autoIntervalMs = 1000;
  // The last step object, or null before any push — SURFACE_SPEC.md,
  // "`lastPush` is the last step, not when it happened". It held a timestamp,
  // which LSP did not, and a client reconnecting could not render the last
  // result from it (RealityEngine_CI#407).
  Json lastPush = Json(nullptr);
  // Skip machines that already have a source instead of reloading them.
  // Off by default; see the constructor note. PE_SOURCE_MERGE=true.
  bool sourceMergeOnly = false;
  // Activate machine sources on load. Off by default; PE_SOURCE_ACTIVATE_ON_LOAD.
  bool sourceActivateOnLoad = false;
  // Intern the corpus test sources at boot — part of ingesting the machines,
  // and the material the ISRE seed queue is composed from. On by default;
  // PE_SOURCE_BOOTSTRAP=off suppresses it.
  bool sourceBootstrapOnStart = true;
  bool triggerDispatchEnabled = false;
  std::string triggerDispatchMode = "dry-run";
  std::string triggerGraphQLEndpoint;
  mutable std::mutex dispatchMutex;
  std::map<std::string, DispatchRecord> dispatchRecords;
  std::deque<std::string> dispatchRecordOrder;
  // The dispatch ledger is a diagnostic window, not an audit trail: a bounded
  // ring, oldest evicted first, lost on restart (INTEGRATION_ROADMAP.md §6 Q2).
  // Capacity is TRIGGER_DISPATCH_LEDGER_LIMIT, default 256, the same in every
  // runtime. It was a constant here while LSP and Scala read the variable with
  // a default of 100, so one run left different histories on different engines.
  size_t dispatchRecordCapacity = 256;
  // localAI/MCP invocation ledger (RealityEngine_Machines#152).
  //
  // The ACP path has recorded every dispatch since it was written; the MCP path
  // recorded nothing at all. An invocation reached localAIStack, returned its
  // answer, and left no trace in the dispatch ledger, the integration status or
  // the audit surface — so a completion could be traced back to the mapping
  // that authorised it but never to the invocation that justified it, and an
  // invocation that was never made was indistinguishable from one nobody
  // recorded.
  //
  // Same shape and same capacity as the dispatch ledger deliberately: one
  // bounded ring, newest-last, so a long-running PE cannot grow without bound
  // and the two ledgers behave alike for anyone reading both.
  mutable std::mutex localAIInvocationMutex;
  mutable Json::Array localAIInvocations;
  static constexpr size_t localAIInvocationCapacity = 256;
  size_t triggerEnvelopesCreated = 0;
  size_t triggerDroppedNoGovernance = 0;
  size_t triggerDroppedNoDispatch = 0;
  size_t triggerDroppedCatalogCold = 0;
  size_t triggerReplaysCreated = 0;
  size_t triggerDispatchErrors = 0;
  // MQTT bridge — optional; null when MQTT_BROKER_HOST is unset.  Owned by
  // PerceptionService so its lifetime is bounded by the service's.
  std::unique_ptr<mqtt::MqttBridge> mqttBridge;
  // The PE's participant clock (RealityEngine_CI#600): its own UUID, lock and
  // marks, booted with the service; and the clock at the newest completed
  // push (stateMutex).
  InstanceClock participantClock = InstanceClock::boot("PE_INSTANCE_UUID");
  InstanceClock::Stamp lastPushClock{participantClock.lamport(), participantClock.commit()};
  // The PE half of K-lines (RealityEngine_CI#603): one composition record per
  // completed push, in <INSTANCE_ISRE_DIR>/<pe_uuid>/ (stateMutex).
  std::unique_ptr<isre::Recorder> isreRecorder = make_isre_recorder();
  // K2 / K7 / K8 A2A Framework service (RealityEngine_CI re-a2a-v0.1, #243, #224).
  a2a::A2AService a2aService{participantClock.instance(), listenPort_};

  std::unique_ptr<isre::Recorder> make_isre_recorder() {
    namespace fs = std::filesystem;
    const char* allocated = std::getenv("PE_INSTANCE_UUID");
    std::string uuid = allocated ? allocated : "";
    std::transform(uuid.begin(), uuid.end(), uuid.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    fs::path dir;
    if (!uuid.empty() && uuid == participantClock.instance()) {
      fs::path parent;
      if (const char* d = std::getenv("INSTANCE_ISRE_DIR"); d && *d) parent = d;
      else {
        fs::path clockDir;
        if (const char* c = std::getenv("INSTANCE_CLOCK_DIR"); c && *c) clockDir = c;
        else {
          const char* home = std::getenv("HOME");
          clockDir = fs::path(home && *home ? home : ".") / ".reality-engine" / "clock";
        }
        parent = clockDir.parent_path() / "isre";
      }
      dir = parent / uuid;
    }
    const char* machinesEnv = std::getenv("MACHINES_DIR");
    const auto taxonomyDir = isre::Taxonomy::dir_for(machinesEnv ? machinesEnv : "");
    auto taxonomy = isre::Taxonomy::load(taxonomyDir);
    const char* on = std::getenv("RE_ISRE_CAPTURE");
    const bool capture = on && (std::string(on) == "1" || std::string(on) == "true");
    // With capture on, a PE whose taxonomy version is missing refuses to boot
    // (SURFACE_SPEC "The corpus carries the taxonomy").
    if (capture && !taxonomy)
      throw std::runtime_error("isreCapture is on and re-source-kinds/" + std::to_string(isre::kTaxonomyVersion) +
                               " is not in the corpus (" + taxonomyDir.string() + ")");
    auto recorder = std::make_unique<isre::Recorder>(participantClock.instance(), kline::Store(dir), std::move(taxonomy));
    recorder->controls().capture = capture;
    recorder->refresh_budget();  // an over-budget population from an earlier run warns from boot
    if (capture) std::cerr << "ISRE composition capture on — store " << (dir.empty() ? std::string("in memory") : dir.string()) << "\n";
    return recorder;
  }
};

} // namespace

int main(int argc, char** argv) {
  int port = argc > 1 ? std::stoi(argv[1]) : 5300;
  std::string realityUrl = argc > 2 ? argv[2] : "http://localhost:5301";
  std::string localAIUrl = argc > 3 ? argv[3] : (std::getenv("LOCAL_AI_API_URL") ? std::getenv("LOCAL_AI_API_URL") : "http://localhost:4000");
  std::string localAIMachinesDir = argc > 4 ? argv[4] : (std::getenv("LOCAL_AI_MACHINES_DIR") ? std::getenv("LOCAL_AI_MACHINES_DIR") : "../localAIStack/data/machines");
  int vectorDimension = argc > 5 ? std::stoi(argv[5]) : (std::getenv("VECTOR_DIMENSION") ? std::stoi(std::getenv("VECTOR_DIMENSION")) : 7680);
  bool bootstrapLocalAI = truthy_env(std::getenv("LOCAL_AI_BOOTSTRAP"));
  // The fold applies a cell's declared arbitration rule (ARBITER_CONTRACT.md
  // §4.4b, RealityEngine_CI#525), so the PE loads the registry the RE loads.
  const char* machinesEnv = std::getenv("MACHINES_DIR");
  ArbitrationRegistry::instance().load(machinesEnv && *machinesEnv ? machinesEnv : "../RealityEngine_Machines/machines");
  http::Server server;
  PerceptionService service(realityUrl, localAIUrl, localAIMachinesDir, vectorDimension, bootstrapLocalAI, port);
  service.mount(server);
  server.listen(port);
  return 0;
}
