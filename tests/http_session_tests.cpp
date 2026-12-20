// Long-lived connection tests for reality::http::Server.
//
// An event stream (SSE) or WebSocket outlives the request that opened it. The
// tcp_stream those sessions are built on comes from HttpSession, which arms a
// per-request deadline (HTTP_SESSION_TIMEOUT_MS) before every read; left armed,
// it closed every /api/engine/stream and /api/events client at the first
// keepalive (15 s in production) and every /ws client at the deadline itself
// (5 s, close code 1006). These run the real server with a 200 ms session
// timeout and a 100 ms heartbeat, and hold each connection open for many times
// the deadline.

#include "reality/http.hpp"
#include "reality/json.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

namespace http = reality::http;
using namespace std::chrono_literals;

namespace {

int failures = 0;

#define EXPECT(cond, label)                                              \
  do { if (!(cond)) {                                                    \
    std::cerr << "FAIL: " << label << " (" << __FILE__ << ":"           \
              << __LINE__ << ")\n";                                      \
    ++failures;                                                          \
  } } while (0)

constexpr int kSessionTimeoutMs = 200;
constexpr int kHeartbeatMs = 100;

int free_port() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  int port = ntohs(addr.sin_port);
  ::close(fd);
  return port;
}

int connect_to(int port) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      timeval tv{0, 50 * 1000};  // 50 ms reads, so the loops below can poll
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      return fd;
    }
    ::close(fd);
    std::this_thread::sleep_for(20ms);
  }
  return -1;
}

void send_all(int fd, const std::string& s) {
  size_t off = 0;
  while (off < s.size()) {
    ssize_t n = ::send(fd, s.data() + off, s.size() - off, 0);
    if (n <= 0) return;
    off += static_cast<size_t>(n);
  }
}

// Read for `duration`, appending to `out`. Returns false if the peer closed.
bool read_for(int fd, std::chrono::milliseconds duration, std::string& out) {
  auto until = std::chrono::steady_clock::now() + duration;
  char buf[4096];
  while (std::chrono::steady_clock::now() < until) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n > 0) { out.append(buf, static_cast<size_t>(n)); continue; }
    if (n == 0) return false;                       // orderly close
    if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
    return false;                                   // reset
  }
  return true;
}

size_t count(const std::string& hay, const std::string& needle) {
  size_t n = 0;
  for (size_t pos = hay.find(needle); pos != std::string::npos; pos = hay.find(needle, pos + needle.size())) ++n;
  return n;
}

void test_sse_outlives_the_session_deadline(int port, const std::shared_ptr<http::Server::SseHub>& hub) {
  int fd = connect_to(port);
  EXPECT(fd >= 0, "sse: connect");
  if (fd < 0) return;
  send_all(fd, "GET /stream HTTP/1.1\r\nHost: localhost\r\nAccept: text/event-stream\r\n\r\n");

  // Ten session deadlines. The bug closed the stream at the first keepalive
  // written after the first deadline.
  std::string got;
  bool open = read_for(fd, std::chrono::milliseconds(kSessionTimeoutMs * 10), got);
  EXPECT(open, "sse: the stream stays open past the per-request session deadline");
  EXPECT(got.find("200 OK") != std::string::npos, "sse: 200 OK");
  EXPECT(got.find(": connected") != std::string::npos, "sse: connected comment");
  EXPECT(count(got, ": keepalive") >= 5, "sse: keepalives keep arriving (got " + std::to_string(count(got, ": keepalive")) + ")");

  // And it still carries events.
  hub->broadcast("{\"stepNumber\":42}");
  std::string after;
  open = read_for(fd, 300ms, after);
  EXPECT(open, "sse: still open after a broadcast");
  EXPECT(after.find("data: {\"stepNumber\":42}") != std::string::npos, "sse: broadcast delivered after the deadline");
  ::close(fd);
}

void test_sse_closed_peer_is_released(int port, const std::shared_ptr<http::Server::SseHub>& hub) {
  // A client that goes away: the heartbeat's failed write must close the
  // session rather than keep it waking forever. Observable here only as "the
  // server keeps serving": broadcasts to a dead peer must not wedge the hub.
  int fd = connect_to(port);
  EXPECT(fd >= 0, "sse-dead: connect");
  if (fd < 0) return;
  send_all(fd, "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
  std::string got;
  read_for(fd, 100ms, got);
  ::close(fd);
  std::this_thread::sleep_for(std::chrono::milliseconds(kHeartbeatMs * 4));
  for (int i = 0; i < 5; ++i) hub->broadcast("{\"stepNumber\":" + std::to_string(i) + "}");

  int fd2 = connect_to(port);
  EXPECT(fd2 >= 0, "sse-dead: a new client still connects");
  if (fd2 < 0) return;
  send_all(fd2, "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
  std::string got2;
  read_for(fd2, 300ms, got2);
  EXPECT(got2.find(": connected") != std::string::npos, "sse-dead: new client served");
  ::close(fd2);
}

void test_websocket_outlives_the_session_deadline(int port, const std::shared_ptr<http::Server::WebSocketHub>& hub) {
  int fd = connect_to(port);
  EXPECT(fd >= 0, "ws: connect");
  if (fd < 0) return;
  send_all(fd,
    "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
  std::string got;
  bool open = read_for(fd, 200ms, got);
  EXPECT(got.find("101") != std::string::npos, "ws: 101 Switching Protocols");

  // Ten session deadlines with nothing sent either way. The bug closed the
  // socket at the first one, mid-read (1006).
  std::string idle;
  open = read_for(fd, std::chrono::milliseconds(kSessionTimeoutMs * 10), idle);
  EXPECT(open, "ws: the socket stays open past the per-request session deadline");

  hub->broadcast("step-42");
  std::string frame;
  open = read_for(fd, 300ms, frame);
  EXPECT(open, "ws: still open after a broadcast");
  // Unmasked server text frame: 0x81, length, payload.
  EXPECT(frame.size() >= 2 + 7 && static_cast<unsigned char>(frame[0]) == 0x81 &&
         frame.find("step-42") != std::string::npos,
         "ws: broadcast delivered after the deadline");
  ::close(fd);
}

}  // namespace

// CI#691 / CPP#185: a body that is not JSON is 400 with the error envelope,
// even from a route whose own handler catches std::exception, and the
// connection stays usable.
void test_invalid_json_body_is_400(int port) {
  for (const std::string bad : {"{nope", "[1,", "hello"}) {
    int fd = connect_to(port);
    EXPECT(fd >= 0, "connect for invalid JSON body");
    if (fd < 0) return;
    send_all(fd, "POST /json HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: "
                 + std::to_string(bad.size()) + "\r\nConnection: close\r\n\r\n" + bad);
    std::string out;
    read_for(fd, 500ms, out);
    ::close(fd);
    EXPECT(out.rfind("HTTP/1.1 400", 0) == 0, "invalid JSON body answers 400: " + bad);
    EXPECT(out.find("application/json") != std::string::npos, "with a JSON content type: " + bad);
    EXPECT(out.find("{\"error\":\"invalid JSON body: ") != std::string::npos, "in the error envelope: " + bad);
  }
}

// PUT /api/config/threshold reads its value with parse_finite_number
// (RealityEngine_CPP#180): the whole value must be a finite number.
void test_parse_finite_number() {
  EXPECT(http::parse_finite_number("0.7") == 0.7, "0.7 parses");
  EXPECT(http::parse_finite_number("1") == 1.0, "1 parses");
  EXPECT(http::parse_finite_number("-0.25") == -0.25, "-0.25 parses");
  EXPECT(http::parse_finite_number("1e-3") == 1e-3, "1e-3 parses");
  for (const char* bad : {"high", "0.7abc", "nan", "NaN", "inf", "-inf", "", " 0.7", "0.7 ", "1e999"})
    EXPECT(!http::parse_finite_number(bad), std::string("refused: '") + bad + "'");
}

void test_query_percent_decoding(int port) {
  int fd = connect_to(port);
  EXPECT(fd >= 0, "query decode: connect");
  if (fd < 0) return;
  const char* req =
      "GET /echo-query?values=1%2C0%2C0%2C0&sequenceId=bsx%2D118%2Dverify&note=hello+world HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Connection: close\r\n\r\n";
  ::send(fd, req, std::strlen(req), 0);
  std::string reply;
  char buf[2048];
  while (true) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    reply.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);
  EXPECT(reply.find("200 OK") != std::string::npos, "query decode: 200 OK");
  EXPECT(reply.find("\"values\":\"1,0,0,0\"") != std::string::npos, "query decode: %2C decoded to comma");
  EXPECT(reply.find("\"sequenceId\":\"bsx-118-verify\"") != std::string::npos, "query decode: %2D decoded to hyphen");
  EXPECT(reply.find("\"note\":\"hello world\"") != std::string::npos, "query decode: + decoded to space");
}

void test_hub_has_subscribers(int port,
                              const std::shared_ptr<http::Server::SseHub>& sseHub,
                              const std::shared_ptr<http::Server::WebSocketHub>& wsHub) {
  EXPECT(!sseHub->has_subscribers(), "sse: no subscribers initially");
  EXPECT(!wsHub->has_subscribers(), "ws: no subscribers initially");

  int sseFd = connect_to(port);
  EXPECT(sseFd >= 0, "has_subscribers sse: connect");
  if (sseFd >= 0) {
    send_all(sseFd, "GET /stream HTTP/1.1\r\nHost: localhost\r\nAccept: text/event-stream\r\n\r\n");
    std::string got;
    read_for(sseFd, 150ms, got);
    EXPECT(sseHub->has_subscribers(), "sse: has_subscribers true while connected");
    EXPECT(!wsHub->has_subscribers(), "ws: still false when only SSE connected");
    sseHub->broadcast("{\"type\":\"state-update\",\"ok\":true}");
    std::string ev;
    read_for(sseFd, 200ms, ev);
    EXPECT(ev.find("data: {\"type\":\"state-update\",\"ok\":true}") != std::string::npos,
           "sse: subscriber still receives broadcast");
    ::close(sseFd);
    // Wait for heartbeat/write failure to drop the dead session.
    auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (sseHub->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
    }
    EXPECT(!sseHub->has_subscribers(), "sse: has_subscribers returns false after disconnect");
  }

  int wsFd = connect_to(port);
  EXPECT(wsFd >= 0, "has_subscribers ws: connect");
  if (wsFd >= 0) {
    send_all(wsFd,
      "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    std::string got;
    read_for(wsFd, 150ms, got);
    EXPECT(wsHub->has_subscribers(), "ws: has_subscribers true while connected");
    wsHub->broadcast("{\"type\":\"push-result\",\"ok\":true}");
    std::string frame;
    read_for(wsFd, 200ms, frame);
    EXPECT(frame.find("{\"type\":\"push-result\",\"ok\":true}") != std::string::npos,
           "ws: subscriber still receives broadcast");
    ::close(wsFd);
    auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (wsHub->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
    }
    EXPECT(!wsHub->has_subscribers(), "ws: has_subscribers returns false after disconnect");
  }
}

void test_idempotency_cache_byte_budget(int port) {
  auto post_with_key = [port](const std::string& key) -> std::string {
    int fd = connect_to(port);
    if (fd < 0) return "";
    std::string req =
        "POST /idem HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n"
        "Idempotency-Key: " + key + "\r\nConnection: close\r\n\r\n{}";
    send_all(fd, req);
    std::string reply;
    char buf[2048];
    while (true) {
      ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      reply.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return reply;
  };

  // Each /idem reply is ~120 bytes; with HTTP_IDEMPOTENCY_CACHE_MAX_BYTES=300
  // at most 2 entries fit at once.
  const std::string first = post_with_key("k1");
  const std::string replay = post_with_key("k1");
  EXPECT(first.find("\"seq\":1") != std::string::npos, "idem: first call executes (seq 1)");
  EXPECT(replay.find("\"seq\":1") != std::string::npos, "idem: retry replays cached reply (seq 1)");

  const std::string second = post_with_key("k2");
  const std::string third = post_with_key("k3");
  EXPECT(second.find("\"seq\":2") != std::string::npos, "idem: k2 executes (seq 2)");
  EXPECT(third.find("\"seq\":3") != std::string::npos, "idem: k3 executes (seq 3)");

  // k3 is newest and remains cached; k1 was evicted by the byte budget.
  const std::string thirdReplay = post_with_key("k3");
  EXPECT(thirdReplay.find("\"seq\":3") != std::string::npos, "idem: newest key k3 still cached");
  const std::string firstEvicted = post_with_key("k1");
  EXPECT(firstEvicted.find("\"seq\":4") != std::string::npos, "idem: oldest key k1 evicted once byte budget exceeded");
}

int main() {
  test_parse_finite_number();
  ::setenv("HTTP_SESSION_TIMEOUT_MS", std::to_string(kSessionTimeoutMs).c_str(), 1);
  ::setenv("SSE_HEARTBEAT_MS", std::to_string(kHeartbeatMs).c_str(), 1);
  ::setenv("HTTP_WORKERS", "2", 1);
  ::setenv("HTTP_IDEMPOTENCY_CACHE_MAX_BYTES", "300", 1);

  auto server = std::make_shared<http::Server>();
  auto sseHub = std::make_shared<http::Server::SseHub>();
  auto wsHub = std::make_shared<http::Server::WebSocketHub>();
  server->sse("/stream", sseHub);
  server->websocket("/ws", wsHub, nullptr);
  // Shaped like the engines' routes: parse, and turn any std::exception into a
  // 500 of the route's own. InvalidJsonBody must pass it.
  server->route("POST", "/json", [](const http::Request& req) {
    try {
      try {
        reality::json::parse(req.body);  // the engines' parse_body
      } catch (const std::exception& e) {
        throw http::InvalidJsonBody{e.what()};
      }
      return http::Response{};
    } catch (const std::exception& e) {
      return http::error_response(e.what(), 500);
    }
  });

  server->route("GET", "/echo-query", [](const http::Request& req) {
    reality::json::Value::Object obj;
    for (const auto& [k, v] : req.queryParams) obj[k] = v;
    return http::json_response(reality::json::stringify(obj), 200);
  });

  int idemSeq = 0;
  server->route("POST", "/idem", [&idemSeq](const http::Request&) {
    ++idemSeq;
    const std::string pad(80, 'x');
    return http::json_response("{\"seq\":" + std::to_string(idemSeq) + ",\"pad\":\"" + pad + "\"}", 200);
  });

  const int port = free_port();
  std::thread([server, port]() { server->listen(port); }).detach();

  test_hub_has_subscribers(port, sseHub, wsHub);
  test_idempotency_cache_byte_budget(port);
  test_sse_outlives_the_session_deadline(port, sseHub);
  test_sse_closed_peer_is_released(port, sseHub);
  test_websocket_outlives_the_session_deadline(port, wsHub);
  test_invalid_json_body_is_400(port);
  test_query_percent_decoding(port);

  if (failures) {
    std::cerr << failures << " http session test(s) failed\n";
  } else {
    std::cout << "http session tests passed\n";
  }
  // listen() never returns; leave without joining its threads.
  std::cout.flush();
  std::_Exit(failures ? 1 : 0);
}
