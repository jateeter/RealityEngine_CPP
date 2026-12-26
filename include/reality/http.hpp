#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace reality::http {

struct Request {
  std::string method;
  std::string path;
  std::string body;
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> pathParams;
  std::map<std::string, std::string> queryParams;
  // How the request arrived (RealityEngine_CI docs/TRANSPORT_SECURITY.md): over
  // TLS, and with a client certificate the lane CA verified. A route open to
  // devices uses them to require a certificate per source.
  bool tls = false;
  bool clientCertificate = false;
};

struct Response {
  int status = 200;
  std::string body = "{}";
  std::string contentType = "application/json";
  // Headers beyond the content type and CORS, written as given (RE-Clock,
  // RealityEngine_CI#600).
  std::vector<std::pair<std::string, std::string>> headers;
};

// A request body that is not valid JSON (SURFACE_SPEC.md "Error envelope",
// owner ruling 2026-11-01, RealityEngine_CI#691). It is bad input: the server
// answers 400 {"error": "invalid JSON body: <parse failure>"}, never 500.
//
// Deliberately not a std::exception. Route handlers catch std::exception for
// their own failures and answer 500 (or their own 400 text); this has to pass
// them and reach the dispatcher, which alone maps it to the 400 envelope, so
// every route that reads a JSON body answers it the same way (CPP#185).
struct InvalidJsonBody {
  std::string message;
};

class SseSession;

class Server {
public:
  using Handler = std::function<Response(const Request&)>;
  class WebSocketConnection {
  public:
    virtual ~WebSocketConnection() = default;
    virtual void send(std::string text) = 0;
  };
  class WebSocketHub {
  public:
    void add(std::shared_ptr<WebSocketConnection> connection);
    bool has_subscribers() const;
    void broadcast(const std::string& text);

  private:
    mutable std::vector<std::weak_ptr<WebSocketConnection>> connections;
    mutable std::mutex mutex;
  };
  using WebSocketOpenHandler = std::function<void(std::shared_ptr<WebSocketConnection>)>;

  class SseHub {
  public:
    bool has_subscribers() const;
    void broadcast(const std::string& text);
  private:
    friend class ::reality::http::SseSession;
    void add(std::weak_ptr<SseSession> session);
    mutable std::vector<std::weak_ptr<SseSession>> sessions;
    mutable std::mutex mutex;
  };

  void route(std::string method, std::string pattern, Handler handler);
  // Run around every request a route, a 404 or a handler failure answers
  // (RealityEngine_CI#600, the participant clock): `beforeRequest` before it is
  // handled, and its response, when it returns one, answers instead (a
  // malformed RE-Clock is refused this way); `afterResponse` on every response
  // before it is written (stamping RE-Clock). Unset, nothing changes.
  std::function<std::optional<Response>(const Request&)> beforeRequest;
  std::function<void(Response&)> afterResponse;
  // A route a client may reach without a client certificate when the server
  // serves TLS (RealityEngine_CI#668, docs/TRANSPORT_SECURITY.md): the PE's
  // device ingest, which a phone reaches with server TLS and a token. With
  // none registered, the handshake itself requires a client certificate.
  void allow_without_client_certificate(std::string pattern);
  bool requires_client_certificate(const std::string& path) const;
  bool has_certificate_optional_routes() const { return !certificateOptional.empty(); }
  void websocket(std::string pattern, std::shared_ptr<WebSocketHub> hub, WebSocketOpenHandler on_open);
  void sse(std::string pattern, std::shared_ptr<SseHub> hub);
  void listen(int port);
  Response handle(Request req) const;
  bool match_websocket(Request& req, std::shared_ptr<WebSocketHub>& hub, WebSocketOpenHandler& on_open) const;
  bool match_sse(Request& req, std::shared_ptr<SseHub>& hub) const;

private:
  struct Route {
    std::string method;
    std::string pattern;
    std::regex regex;
    std::vector<std::string> params;
    Handler handler;
  };
  struct WebSocketRoute {
    std::string pattern;
    std::regex regex;
    std::vector<std::string> params;
    std::shared_ptr<WebSocketHub> hub;
    WebSocketOpenHandler on_open;
  };
  struct SseRoute {
    std::string pattern;
    std::regex regex;
    std::vector<std::string> params;
    std::shared_ptr<SseHub> hub;
  };
  std::vector<Route> routes;
  std::vector<WebSocketRoute> websocketRoutes;
  std::vector<SseRoute> sseRoutes;
  std::vector<std::regex> certificateOptional;
};

// Lane TLS (RealityEngine_CI#668, the runtime contract in its
// docs/TRANSPORT_SECURITY.md). Read from RE_TLS_CERT, RE_TLS_KEY, RE_TLS_CA and
// RE_TLS_CRL. When RE_TLS_CERT is set, Server::listen serves TLS 1.3 only on the
// same port, with no plaintext listener, and outbound https to an internal peer
// verifies against RE_TLS_CA alone and presents this certificate.
struct TlsSettings {
  std::string cert, key, ca, crl;
  bool serving() const { return !cert.empty(); }
  bool lane() const { return !ca.empty(); }
};
TlsSettings tls_settings_from_env();
// Internal peers trust the lane CA only; anything else is an external party,
// verified against the system store for that link only.
bool is_internal_host(const std::string& host);

Response json_response(const std::string& body, int status = 200);
Response error_response(const std::string& message, int status = 400);
// A query value read as a number: the whole string must parse, and the result
// must be finite. "0.7abc", "nan", "inf" and "" are refused (std::nullopt), so a
// route answers 400 and changes nothing (SURFACE_SPEC.md, PUT
// /api/config/threshold; RealityEngine_CI#674).
std::optional<double> parse_finite_number(const std::string& text);
// The participant clock on outbound calls (RealityEngine_CI#600): `stamp`
// ticks and returns the RE-Clock value for a request to an internal peer, and
// `receive` takes each such response's RE-Clock (or none). Unset, nothing is
// stamped. External parties are never stamped.
void set_client_clock(std::function<std::string()> stamp,
                      std::function<void(const std::optional<std::string>&)> receive);
std::string request_json(const std::string& method, const std::string& url, const std::string& body = "");
std::string request_json(const std::string& method, const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers, int timeoutMs = 0);
std::string post_json(const std::string& url, const std::string& body);
std::string get(const std::string& url);
void close_persistent_connections();

} // namespace reality::http
