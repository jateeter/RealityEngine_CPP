#include "reality/kline.hpp"
#include "reality/snapshot.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <fcntl.h>
#include <unistd.h>

namespace reality::kline {
namespace fs = std::filesystem;

// ── JCS, SHA-256, the corpus fingerprint ────────────────────────────────────

namespace {

void append_jcs_string(std::string& out, const std::string& s) {
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
}

// JCS orders keys by UTF-16 code units. UTF-8 byte order agrees except where a
// supplementary character (4 bytes) meets U+E000..U+FFFF (3 bytes, lead byte
// 0xEE/0xEF): UTF-16 puts the surrogate pair (0xD800..) first.
std::u16string utf16(const std::string& s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp;
    size_t n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c >> 5) == 0x6) { cp = c & 0x1F; n = 2; }
    else if ((c >> 4) == 0xE) { cp = c & 0x0F; n = 3; }
    else { cp = c & 0x07; n = 4; }
    for (size_t k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    i += n;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back(static_cast<char16_t>(cp));
    }
  }
  return out;
}

void append_jcs(std::string& out, const Json& v) {
  if (v.is_null()) { out += "null"; return; }
  if (v.is_bool()) { out += v.as_bool() ? "true" : "false"; return; }
  if (v.is_number()) { out += json::format_double(v.as_number()); return; }
  if (v.is_string()) { append_jcs_string(out, v.as_string()); return; }
  if (v.is_array()) {
    out.push_back('[');
    bool first = true;
    for (const auto& item : v.array()) {
      if (!first) out.push_back(',');
      first = false;
      append_jcs(out, item);
    }
    out.push_back(']');
    return;
  }
  std::vector<const std::pair<const std::string, Json>*> entries;
  for (const auto& kv : v.object()) entries.push_back(&kv);
  std::sort(entries.begin(), entries.end(), [](auto* a, auto* b) { return utf16(a->first) < utf16(b->first); });
  out.push_back('{');
  bool first = true;
  for (auto* kv : entries) {
    if (!first) out.push_back(',');
    first = false;
    append_jcs_string(out, kv->first);
    out.push_back(':');
    append_jcs(out, kv->second);
  }
  out.push_back('}');
}

}  // namespace

std::string jcs(const Json& value) {
  std::string out;
  append_jcs(out, value);
  return out;
}

std::string sha256_hex(const std::string& bytes) {
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int n = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), md, &n, EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("SHA-256 failed");
  std::ostringstream hex;
  for (unsigned int i = 0; i < n; ++i) hex << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(md[i]);
  return hex.str();
}

std::string corpus_fingerprint(const std::vector<std::pair<std::string, Json>>& declared) {
  std::vector<std::pair<std::string, std::string>> lines;
  lines.reserve(declared.size());
  for (const auto& [name, machine] : declared) lines.emplace_back(name, sha256_hex(jcs(machine)));
  std::sort(lines.begin(), lines.end());  // by name bytes, then hex
  std::string all;
  for (const auto& [name, hex] : lines) all += name + "\t" + hex + "\n";
  return sha256_hex(all);
}

Json Stamp::json() const {
  return Json::Object{{"instance", instance}, {"lamport", static_cast<double>(lamport)},
                      {"commit", static_cast<double>(commit)}, {"step", static_cast<double>(step)}};
}

Stamp Stamp::from(const Json& j) {
  Stamp s;
  s.instance = j.at("instance").as_string();
  s.lamport = static_cast<long long>(j.at("lamport").as_number());
  s.commit = static_cast<long long>(j.at("commit").as_number());
  s.step = static_cast<long>(j.at("step").as_number());
  return s;
}

// ── The store ───────────────────────────────────────────────────────────────

namespace {

void write_durable(const fs::path& path, const std::string& bytes) {
  const fs::path tmp = path.string() + ".tmp";
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) throw std::runtime_error("cannot write " + tmp.string());
  const char* p = bytes.data();
  size_t left = bytes.size();
  while (left > 0) {
    ssize_t w = ::write(fd, p, left);
    if (w < 0) { ::close(fd); throw std::runtime_error("write failed: " + tmp.string()); }
    p += w;
    left -= static_cast<size_t>(w);
  }
  ::fsync(fd);
  ::close(fd);
  fs::rename(tmp, path);
}

std::string read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

long long segment_commit(const std::string& name) {
  // segment-<commit>.jsonl
  const auto dash = name.find('-');
  const auto dot = name.rfind('.');
  if (dash == std::string::npos || dot == std::string::npos || dot <= dash) return -1;
  try { return std::stoll(name.substr(dash + 1, dot - dash - 1)); } catch (...) { return -1; }
}

}  // namespace

Store::Store(fs::path dir) : dir_(std::move(dir)) {
  if (dir_.empty()) { loaded_ = true; return; }
  fs::create_directories(dir_);
}

void Store::ensure_loaded() const {
  if (!loaded_) const_cast<Store*>(this)->load();
}

void Store::load() {
  loaded_ = true;
  if (dir_.empty()) return;  // in memory (a default-constructed store): nothing on disk
  std::map<std::string, Segment> known;
  if (fs::exists(dir_ / "manifest.json")) {
    Json m = json::parse(read_file(dir_ / "manifest.json"));
    for (const auto& s : m.at("segments").array()) {
      Segment seg;
      seg.name = s.at("segment").as_string();
      seg.sealed = s.at("sealed").as_bool();
      seg.exported = s.at("exported").as_bool();
      seg.sha256 = s.at("sha256").as_string();
      seg.fingerprint = s.at("fingerprint").as_string();
      seg.archived = s.at("archived").as_bool();
      seg.format = s.at("format").as_string();
      known[seg.name] = seg;
    }
  }
  std::vector<std::string> names;
  for (const auto& e : fs::directory_iterator(dir_)) {
    const auto n = e.path().filename().string();
    if (n.rfind("segment-", 0) == 0 && e.path().extension() == ".jsonl" && segment_commit(n) >= 0) names.push_back(n);
  }
  std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return segment_commit(a) < segment_commit(b); });
  for (size_t i = 0; i < names.size(); ++i) {
    const fs::path path = dir_ / names[i];
    std::string bytes = read_file(path);
    // A half-written last record is truncated: everything after the last
    // newline, or a final line that does not parse.
    size_t good = bytes.rfind('\n');
    good = good == std::string::npos ? 0 : good + 1;
    if (good != bytes.size()) {
      fs::resize_file(path, good);
      bytes.resize(good);
    }
    Segment seg = known.count(names[i]) ? known[names[i]] : Segment{};
    seg.name = names[i];
    seg.firstCommit = segment_commit(names[i]);
    seg.bytes = bytes.size();
    std::uint64_t offset = 0;
    std::istringstream lines(bytes);
    std::string line;
    while (std::getline(lines, line)) {
      try {
        index_line(line, seg.name, offset, 0);
      } catch (...) {
        // An unparseable line inside a segment: leave it, it is not a record.
      }
      offset += line.size() + 1;
    }
    for (const auto& m : metas_)
      if (m.segment == seg.name && !m.format.empty()) { if (seg.format.empty()) seg.format = m.format; break; }
    segments_.push_back(seg);
  }
  write_index();
}

void Store::index_line(const std::string& raw, const std::string& segment, std::uint64_t offset, size_t line) {
  Json j = json::parse(raw);
  const std::string format = j.at("format").as_string();
  if (format == "re-kline/1" || format == "re-kline/2" || format == "re-kline/3" || format == "re-kline/4") {
    Meta m;
    m.id = j.at("id").as_string();
    m.format = format;
    m.machine = j.at("focal").at("machine").as_string();
    m.sequence = j.at("focal").at("sequence").as_string();
    m.outcome = j.at("outcome").as_string();
    // A re-kline/1 record reads as an episode departure (SURFACE_SPEC "Record").
    m.kind = format != "re-kline/1" ? j.at("kind").as_string("episode") : "episode";
    m.openReason = format != "re-kline/1" ? j.at("open").at("reason").as_string("departure") : "departure";
    for (auto& seg : segments_)
      if (seg.name == segment && seg.format.empty()) seg.format = format;
    m.closeCommit = static_cast<long long>(j.at("close").at("commit").as_number());
    m.closeStep = static_cast<long>(j.at("close").at("step").as_number());
    m.openStep = static_cast<long>(j.at("open").at("step").as_number());
    m.segment = segment;
    m.offset = offset;
    m.line = line;
    byId_[m.id] = metas_.size();
    metas_.push_back(std::move(m));
  } else if (format == "re-isre-composition/1") {
    // The PE's composition records, one per committed step, keyed by the RE's
    // commit (RealityEngine_CI#603, "The PE half").
    Meta m;
    m.closeCommit = static_cast<long long>(j.at("re").at("commit").as_number());
    m.closeStep = static_cast<long>(j.at("re").at("step").as_number());
    m.id = std::to_string(m.closeCommit);
    m.segment = segment;
    m.offset = offset;
    m.line = line;
    byId_[m.id] = metas_.size();
    metas_.push_back(std::move(m));
  } else if (format == "re-kline-event/1") {
    events_[j.at("kline").as_string()].emplace_back(static_cast<long>(j.at("through").as_number()), raw);
  }
}

Store::Segment& Store::active_segment(const std::string& fingerprint, long long commit, const std::string& format) {
  if (!segments_.empty()) {
    Segment& last = segments_.back();
    if (!last.sealed) {
      const bool otherCorpus = !last.fingerprint.empty() && last.fingerprint != fingerprint && last.bytes > 0;
      // A store writes one K-line format per segment: a change seals it, as a
      // fingerprint change does (SURFACE_SPEC "Record", re-kline/2).
      const bool otherFormat = !format.empty() && !last.format.empty() && last.format != format;
      if (!otherCorpus && !otherFormat && last.bytes < kSealBytes) {
        if (last.fingerprint.empty()) last.fingerprint = fingerprint;
        return last;
      }
      seal(last);
    }
  }
  Segment s;
  s.name = "segment-" + std::to_string(commit) + ".jsonl";
  s.firstCommit = commit;
  s.fingerprint = fingerprint;
  segments_.push_back(s);
  write_manifest();
  return segments_.back();
}

void Store::seal(Segment& s) {
  s.sealed = true;
  if (persistent()) s.sha256 = sha256_hex(read_file(dir_ / s.name));
  write_manifest();
}

void Store::append(const std::vector<Json>& lines, const std::string& fingerprint, long long commit) {
  ensure_loaded();
  if (lines.empty()) return;
  std::string format;
  for (const auto& l : lines) {
    const std::string f = l.at("format").as_string();
    if (f == "re-kline/1" || f == "re-kline/2" || f == "re-kline/3" || f == "re-kline/4") { format = f; break; }
  }
  Segment& seg = active_segment(fingerprint, commit, format);
  std::string bytes;
  std::vector<std::pair<std::string, std::uint64_t>> raws;
  std::uint64_t offset = seg.bytes;
  for (const auto& l : lines) {
    std::string raw = jcs(l);
    raws.emplace_back(raw, offset);
    offset += raw.size() + 1;
    bytes += raw;
    bytes.push_back('\n');
  }
  if (persistent()) {
    const fs::path path = dir_ / seg.name;
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) throw std::runtime_error("cannot append to " + path.string());
    const char* p = bytes.data();
    size_t left = bytes.size();
    while (left > 0) {
      ssize_t w = ::write(fd, p, left);
      if (w < 0) { ::close(fd); throw std::runtime_error("append failed: " + path.string()); }
      p += w;
      left -= static_cast<size_t>(w);
    }
    ::fsync(fd);  // durable before the step's completion is published
    ::close(fd);
  }
  for (auto& [raw, off] : raws) {
    if (!persistent()) lines_.push_back(raw);
    index_line(raw, seg.name, off, persistent() ? 0 : lines_.size() - 1);
  }
  seg.bytes += bytes.size();
  seg.lastCommit = commit;
  // index.json is a cache of what the segments hold, rebuilt at boot; it is
  // rewritten when a segment seals and every 64 appends, not on every step.
  static thread_local unsigned appends = 0;
  if (++appends % 64 == 0) write_index();
}

void Store::checkpoint(const Json& open) {
  ensure_loaded();
  if (!persistent()) return;
  write_durable(dir_ / "open.json", jcs(open) + "\n");
}

std::optional<Json> Store::read_checkpoint() const {
  if (!persistent() || !fs::exists(dir_ / "open.json")) return std::nullopt;
  try {
    return json::parse(read_file(dir_ / "open.json"));
  } catch (...) {
    return std::nullopt;
  }
}

std::string Store::raw_at(const Meta& m) const {
  ensure_loaded();
  if (!persistent()) return lines_.at(m.line);
  std::ifstream in(dir_ / m.segment, std::ios::binary);
  in.seekg(static_cast<std::streamoff>(m.offset));
  std::string line;
  std::getline(in, line);
  return line;
}

std::vector<std::string> Store::raw_events(const std::string& id) const {
  ensure_loaded();
  std::vector<std::string> out;
  auto it = events_.find(id);
  if (it != events_.end())
    for (const auto& [_, raw] : it->second) out.push_back(raw);
  return out;
}

Json Store::record_at(const Meta& m) const {
  ensure_loaded();
  Json j = json::parse(raw_at(m));
  // A sustain-end appended later belongs on the record as served.
  auto it = events_.find(m.id);
  if (it != events_.end() && !it->second.empty()) {
    j.object()["sustain"] = Json::Object{{"through", static_cast<double>(it->second.back().first)}, {"ended", true}};
  }
  return j;
}

std::optional<Json> Store::record(const std::string& id) const {
  ensure_loaded();
  auto it = byId_.find(id);
  if (it == byId_.end()) return std::nullopt;
  return record_at(metas_[it->second]);
}

Json Store::stats(const Controls& controls) const {
  ensure_loaded();
  Json::Object byOutcome, byMachine, byOpenReason, byKind;
  for (const auto& m : metas_) {
    byOutcome[m.outcome] = byOutcome[m.outcome].as_number() + 1;
    if (!m.format.empty()) {  // a K-line, not a composition record
      byOpenReason[m.openReason] = byOpenReason[m.openReason].as_number() + 1;
      byKind[m.kind] = byKind[m.kind].as_number() + 1;
    }
    Json& per = byMachine[m.machine];
    if (!per.is_object()) per = Json::Object{};
    per.object()[m.outcome] = per.object()[m.outcome].as_number() + 1;
  }
  std::uint64_t bytes = 0;
  size_t live = 0;
  for (const auto& s : segments_) if (!s.archived) { bytes += s.bytes; ++live; }
  Json::Array warns;
  for (const auto& w : warnings(controls)) warns.emplace_back(w);
  return Json::Object{{"byOutcome", byOutcome}, {"byMachine", byMachine},
                      {"byOpenReason", byOpenReason}, {"byKind", byKind},
                      {"segments", static_cast<double>(live)}, {"bytes", static_cast<double>(bytes)},
                      {"budget", static_cast<double>(controls.storeMaxBytes)}, {"warnings", warns}};
}

std::vector<std::string> Store::warnings(const Controls& controls) const {
  ensure_loaded();
  std::uint64_t sealed = 0;
  size_t unexported = 0;
  for (const auto& s : segments_) {
    if (s.archived || !s.sealed) continue;
    sealed += s.bytes;
    if (!s.exported) ++unexported;
  }
  std::vector<std::string> out;
  if (static_cast<long long>(sealed) > controls.storeMaxBytes && unexported > 0)
    out.push_back(controls.budgetName + " reached: " + std::to_string(unexported) +
                  " unexported sealed segment(s) are kept; export them to free space");
  return out;
}

void Store::mark_exported(const std::set<std::string>& names) {
  ensure_loaded();
  for (auto& s : segments_) if (names.count(s.name)) s.exported = true;
  write_manifest();
  refresh_warnings(lastControls_);
}

void Store::refresh_warnings(const Controls& controls) {
  ensure_loaded();
  lastControls_ = controls;
  auto w = warnings(controls);
  std::lock_guard<std::mutex> lock(warnCache_->m);
  warnCache_->warnings = std::move(w);
}

std::vector<std::string> Store::cached_warnings() const {
  std::lock_guard<std::mutex> lock(warnCache_->m);
  return warnCache_->warnings;
}

void Store::enforce_budget(const Controls& controls) {
  ensure_loaded();
  enforce_budget_now(controls);
  refresh_warnings(controls);
}

void Store::enforce_budget_now(const Controls& controls) {
  auto sealedBytes = [&] {
    std::uint64_t b = 0;
    for (const auto& s : segments_) if (s.sealed && !s.archived) b += s.bytes;
    return b;
  };
  bool moved = false;
  while (static_cast<long long>(sealedBytes()) > controls.storeMaxBytes) {
    auto it = std::find_if(segments_.begin(), segments_.end(),
                           [](const Segment& s) { return s.sealed && s.exported && !s.archived; });
    if (it == segments_.end()) break;  // never evict an unexported segment
    if (persistent()) {
      fs::create_directories(dir_ / "archive");
      fs::rename(dir_ / it->name, dir_ / "archive" / it->name);
    }
    it->archived = true;
    moved = true;
  }
  if (!moved) return;
  // Archived records leave the live population.
  std::vector<Meta> kept;
  byId_.clear();
  std::set<std::string> gone;
  for (const auto& s : segments_) if (s.archived) gone.insert(s.name);
  for (auto& m : metas_) {
    if (gone.count(m.segment)) continue;
    byId_[m.id] = kept.size();
    kept.push_back(std::move(m));
  }
  metas_ = std::move(kept);
  write_manifest();
  write_index();
}

void Store::write_manifest() const {
  if (!persistent()) return;
  Json::Array segs;
  for (const auto& s : segments_)
    segs.push_back(Json::Object{{"segment", s.name}, {"sealed", s.sealed}, {"exported", s.exported},
                                {"sha256", s.sha256}, {"fingerprint", s.fingerprint}, {"archived", s.archived},
                                {"format", s.format},
                                {"bytes", static_cast<double>(s.bytes)}});
  write_durable(dir_ / "manifest.json", jcs(Json::Object{{"segments", segs}}) + "\n");
}

void Store::write_index() const {
  if (!persistent()) return;
  Json::Object ids, counts;
  for (const auto& m : metas_) {
    ids[m.id] = Json::Object{{"segment", m.segment}, {"offset", static_cast<double>(m.offset)}};
    const std::string key = m.machine + "\t" + m.sequence;
    Json& c = counts[key];
    if (!c.is_object()) c = Json::Object{};
    c.object()[m.outcome] = c.object()[m.outcome].as_number() + 1;
  }
  write_durable(dir_ / "index.json", jcs(Json::Object{{"ids", ids}, {"counts", counts}}) + "\n");
}

// ── The tracker ─────────────────────────────────────────────────────────────

namespace {

bool overlaps(const RegionMapping& a, const RegionMapping& b) {
  return a.length > 0 && b.length > 0 && a.offset < b.offset + b.length && b.offset < a.offset + a.length;
}

Json entry_json(const TrajectoryEntry& e, const std::vector<RegionMapping>& keep) {
  Json::Array nz;
  for (const auto& c : e.nonZero) {
    bool in = keep.empty();
    for (const auto& r : keep)
      if (c.index >= r.offset && c.index < r.offset + r.length) { in = true; break; }
    if (in) nz.push_back(Json::Object{{"index", static_cast<double>(c.index)}, {"value", c.value}});
  }
  return Json::Object{{"stepNumber", static_cast<double>(e.stepNumber)}, {"length", static_cast<double>(e.length)},
                      {"nonZero", nz}};
}

Json vector_json(const Vector& v) {
  Json::Array a;
  for (double x : v) a.emplace_back(x);
  return a;
}

Json actives_json(std::vector<ActiveEntry> list) {
  std::sort(list.begin(), list.end(), [](const ActiveEntry& a, const ActiveEntry& b) {
    if (a.machine != b.machine) return a.machine < b.machine;
    if (a.sequence != b.sequence) return a.sequence < b.sequence;
    return a.event < b.event;
  });
  Json::Array out;
  for (const auto& e : list)
    out.push_back(Json::Object{{"machine", e.machine}, {"sequence", e.sequence}, {"event", e.event},
                               {"justMatched", e.justMatched}});
  return out;
}

std::string comparator_name(ComparatorType t) {
  return t == ComparatorType::Custom ? "equals" : to_string(t);
}

Json threshold_of(ComparatorType t, const VectorElement& e) {
  switch (t) {
    case ComparatorType::Equals:
    case ComparatorType::Custom: return nullptr;
    case ComparatorType::Threshold: return e.threshold.value_or(0.1);
    case ComparatorType::Pattern: return e.threshold.value_or(0.5);
    case ComparatorType::Gte: return e.threshold.value_or(0.5);
  }
  return nullptr;
}

// The first comparison that failed for `event` against `input`.
Json difference_of(const RealityEvent& event, const Vector& input, const RegionMapping& region) {
  MatchResult mr = event.match(input);
  size_t idx = 0;
  if (auto it = mr.metadata.find("failedAtIndex"); it != mr.metadata.end()) idx = static_cast<size_t>(it->second.as_number());
  if (idx >= event.elements.size()) idx = 0;
  const VectorElement* elem = event.elements.empty() ? nullptr : &event.elements[idx];
  ComparatorType t = elem ? elem->comparatorType.value_or(event.matchAlgorithm) : event.matchAlgorithm;
  return Json::Object{
    {"expected", Json::Array{event.id}},
    {"elementIndex", static_cast<double>(idx)},
    {"cell", static_cast<double>(region.offset + static_cast<int>(idx))},
    {"value", idx < input.size() ? input[idx] : 0.0},
    {"comparator", comparator_name(t)},
    {"threshold", elem ? threshold_of(t, *elem) : Json(nullptr)},
    {"cells", Json::Array{static_cast<double>(region.offset), static_cast<double>(region.offset + region.length - 1)}}};
}

std::vector<ActiveEntry> initial_actives(const Machine& m) {
  std::vector<ActiveEntry> out;
  for (const auto& [sid, seq] : m.sequence_map())
    for (const auto& [eid, ev] : seq.event_map())
      if (ev.isInitial) out.push_back({m.name, sid, eid, false});
  return out;
}

}  // namespace

Tracker::Tracker(std::string instance, Store store, Tick tick)
    : instance_(std::move(instance)), store_(std::move(store)), tick_(std::move(tick)) {}

Stamp Tracker::stamp(long long lamport, long step, long long commit) const {
  return Stamp{instance_, lamport, commit, step};
}

std::vector<ActiveEntry> Tracker::actives_of(const Machine& m) {
  std::vector<ActiveEntry> out;
  for (const auto& [sid, seq] : m.sequence_map())
    for (const auto& [eid, ev] : seq.event_map())
      if (ev.is_active()) out.push_back({m.name, sid, eid, ev.was_just_matched()});
  return out;
}

const Tracker::StepRecord* Tracker::record_for(long step) const {
  for (const auto& r : ring_) if (r.step == step) return &r;
  return nullptr;
}

std::vector<ActiveEntry> Tracker::active_at(const std::string& machine, long step) const {
  // The newest change at or before `step`, else the state before the ring.
  for (auto it = ring_.rbegin(); it != ring_.rend(); ++it) {
    if (it->step > step) continue;
    auto c = it->changed.find(machine);
    if (c != it->changed.end()) return c->second;
  }
  auto b = baseline_.find(machine);
  return b == baseline_.end() ? std::vector<ActiveEntry>{} : b->second;
}

std::vector<std::string> Tracker::open_ids() const {
  std::vector<std::string> out;
  for (const auto& k : open_) out.push_back(k.id);
  for (const auto& s : sustain_) out.push_back(s.id);
  return out;
}

Json Tracker::held_at(const std::set<std::string>& machines, long step) const {
  const std::vector<PerceptualSpaceRuntime::HeldSnapshot>* held = &baselineHeld_;
  for (auto it = ring_.rbegin(); it != ring_.rend(); ++it)
    if (it->step <= step) { held = &it->held; break; }
  std::vector<PerceptualSpaceRuntime::HeldSnapshot> out;
  for (const auto& e : *held) if (machines.count(e.machine)) out.push_back(e);
  return snapshot::held_json(out);
}

void Tracker::set_baseline(const std::map<std::string, Machine>& running,
                           const std::vector<PerceptualSpaceRuntime::HeldSnapshot>& held) {
  begin_if_pending();
  baseline_.clear();
  current_.clear();
  baselineHeld_ = held;
  for (const auto& [_, m] : running) baseline_[m.name] = actives_of(m);
  baselineSet_ = true;
}

namespace {

std::map<int, double> cells_in(const TrajectoryEntry& e, const RegionMapping& r) {
  std::map<int, double> out;
  for (const auto& c : e.nonZero)
    if (c.index >= r.offset && c.index < r.offset + r.length) out[c.index] = c.value;
  return out;
}

long deviation(const std::map<int, double>& now, const std::map<int, double>& rest) {
  long d = 0;
  for (const auto& [i, v] : now) {
    auto it = rest.find(i);
    if (it == rest.end() || it->second != v) ++d;
  }
  for (const auto& [i, _] : rest)
    if (!now.count(i)) ++d;
  return d;
}

int rank_of(const std::string& reason) {
  if (reason == "continuation") return 0;
  if (reason == "entry") return 1;
  return 3;
}

}  // namespace

void Tracker::on_step(const StepView& v) {
  begin_if_pending();
  if (!controls_.capture || !v.simulation || !v.running) return;
  const SimulationStep& sim = *v.simulation;
  const auto& running = *v.running;
  const long k = v.step;
  fingerprint_ = v.fingerprint;
  delta_ = StepDelta{};
  delta_.step = k;

  // Machines by corpus name, and their step results.
  std::map<std::string, const Machine*> byName;
  for (const auto& [id, m] : running) {
    byName[m.name] = &m;
    domains_[m.name] = machine_domain(m);
  }
  std::map<std::string, const MachineStepResult*> results;
  for (const auto& [id, r] : sim.machineResults) {
    auto it = running.find(id);
    if (it != running.end()) results[it->second.name] = &r;
  }
  if (ring_.empty() && current_.empty() && !baselineSet_) {
    for (const auto& [name, m] : byName) baseline_[name] = initial_actives(*m);
  }
  baselineSet_ = false;

  // ── The step record (pushed now: closes this step read it) ──
  StepRecord rec;
  rec.step = k;
  rec.commit = v.commit;
  if (v.isre) rec.isre = *v.isre;
  if (v.osre) rec.osre = *v.osre;
  if (v.held) rec.held = *v.held;
  for (const auto& op : sim.mergeBatch) if (!op.hold) rec.ops.push_back({op.machineName, op.region, op.values, op.sequenceIds});
  std::map<std::string, std::vector<ActiveEntry>> beforeOf;  // active(before k), per machine
  for (const auto& [name, m] : byName) {
    if (m->perceptualMapping)
      rec.regions[name] = {m->perceptualMapping->input, std::optional<RegionMapping>(m->perceptualMapping->output)};
    auto now = actives_of(*m);
    auto prev = current_.find(name);
    const std::vector<ActiveEntry>& before = prev != current_.end() ? prev->second
                                             : (baseline_.count(name) ? baseline_[name] : initial_actives(*m));
    beforeOf[name] = before;
    if (!(now == before)) rec.changed[name] = now;
    current_[name] = std::move(now);
  }

  // ── Boundaries, per sequence ──
  struct Touch {
    size_t openIndex = SIZE_MAX;  // into open_ (existing) or opened (new)
    bool isNew = false;
    int milestones = 0;
    std::string closeOutcome;     // empty: still open
    Json difference = nullptr;
    std::string subsumedBy;
    std::string sustainEndOf;     // a sustain that ended (Sustain id)
    long sustainThrough = 0;
    std::string machine, sequence;
    long openStep = 0;
    int rank = 3;
    std::string activator;
    std::set<std::string> startHeld;  // what it held, or opened on, at the start of k
    int carry = -1;               // the continuation its close opens
    bool isFlow = false;          // a flow K-line (phase 2): ticks after its machine's episodes
  };
  std::vector<Touch> touches;
  std::vector<Open> opened;
  std::vector<Carry> nextCarries;

  // Who held each event before this step: (machine, sequence, event) -> id,
  // with what this step's carries hold (reading 3).
  std::map<std::tuple<std::string, std::string, std::string>, std::string> holder;
  for (const auto& kl : open_)
    for (const auto& e : kl.held) holder[{kl.machine, kl.sequence, e}] = kl.id;
  for (const auto& s : sustain_) holder[{s.machine, s.sequence, s.event}] = s.id;

  std::vector<bool> stillOpen(open_.size(), true);
  std::vector<Carry> carries = std::move(carries_);
  carries_.clear();

  auto newOpen = [&](const std::string& name, const Machine* m, const std::string& sid, const std::string& reason,
                     const std::string& activator) {
    Open kl;
    kl.machine = name;
    kl.sequence = sid;
    kl.activator = activator;
    kl.reason = reason;
    kl.rank = rank_of(reason);
    kl.maxSpan = controls_.maxSpan;
    kl.open = stamp(0, k, v.commit);
    kl.input = m->perceptualMapping ? m->perceptualMapping->input : RegionMapping{};
    if (m->perceptualMapping) kl.output = m->perceptualMapping->output;
    if (const StepRecord* r = record_for(k - 1)) {
      kl.rest = k - 1;
      kl.restIn = cells_in(r->isre, kl.input);
      kl.restOut = cells_in(r->osre, kl.output);
    }
    kl.focalActiveBefore = actives_json(active_at(name, k - 1));
    kl.focalHeldBefore = held_at({name}, k - 1);
    return kl;
  };

  for (const auto& [name, m] : byName) {
    auto rit = results.find(name);
    if (rit == results.end()) continue;
    const auto& seqResults = rit->second->transitionResult.sequenceResults;
    const Vector& input = rit->second->transitionResult.inputVector;
    const RegionMapping inRegion = m->perceptualMapping ? m->perceptualMapping->input : RegionMapping{};
    // Every event that matched on this machine, by (sequence, event), and
    // whether one without successors did (readings 14 and 18).
    std::vector<std::pair<std::string, std::string>> machineMatched;
    bool finalMatched = false;
    for (const auto& [sid, seq] : m->sequence_map()) {
      auto sr = seqResults.find(sid);
      if (sr == seqResults.end()) continue;
      const std::set<std::string> matched(sr->second.matchedVectors.begin(), sr->second.matchedVectors.end());
      for (const auto& e : matched) {
        machineMatched.push_back({sid, e});
        auto it = seq.event_map().find(e);
        if (it != seq.event_map().end() && it->second.next_vector_ids().empty()) finalMatched = true;
      }
      const std::set<std::string> activated(sr->second.activatedVectors.begin(), sr->second.activatedVectors.end());
      const auto& events = seq.event_map();
      auto isActive = [&](const std::string& e) { auto it = events.find(e); return it != events.end() && it->second.is_active(); };
      auto isInitialEv = [&](const std::string& e) { auto it = events.find(e); return it != events.end() && it->second.isInitial; };
      std::map<std::string, std::string> claimed;  // successor -> K-line id (or "#new")

      auto pathEntry = [&](const RealityEvent& ev) {
        PathEntry p;
        p.event = ev.id;
        p.step = k;
        p.milestone = !ev.output_vectors().empty() && !ev.next_vector_ids().empty();
        Json::Array outs;
        for (const auto& o : ev.output_vectors()) outs.push_back(vector_json(o.vector));
        p.outputs = outs;
        return p;
      };

      // 1. Continuations of the previous step's windowed closes.
      size_t firstNew = opened.size();
      for (auto& c : carries) {
        if (c.machine != name || c.sequence != sid) continue;
        Open kl = newOpen(name, m, sid, c.reason, c.held.empty() ? std::string() : *c.held.begin());
        kl.held = c.held;
        kl.continues = c.continues;
        opened.push_back(std::move(kl));
      }
      // 2. Entries: a non-initial event active before k that no K-line holds.
      std::set<std::string> carriedHeld;
      for (size_t i = firstNew; i < opened.size(); ++i) carriedHeld.insert(opened[i].held.begin(), opened[i].held.end());
      for (const auto& a : beforeOf[name]) {
        if (a.sequence != sid || isInitialEv(a.event) || !events.count(a.event)) continue;
        if (holder.count({name, sid, a.event}) || carriedHeld.count(a.event)) continue;
        Open kl = newOpen(name, m, sid, "entry", a.event);
        kl.held.insert(a.event);
        carriedHeld.insert(a.event);
        opened.push_back(std::move(kl));
      }
      std::stable_sort(opened.begin() + static_cast<long>(firstNew), opened.end(), [](const Open& a, const Open& b) {
        return std::tie(a.rank, a.activator) < std::tie(b.rank, b.activator);
      });
      // What a K-line held before this step's advance: a held initial event's
      // match advances it, and opens no departure.
      std::set<std::string> preHeld = carriedHeld;
      for (const auto& [key, _] : holder)
        if (std::get<0>(key) == name && std::get<1>(key) == sid) preHeld.insert(std::get<2>(key));

      // 3. Advance and close every held K-line, older first.
      struct Ref { bool isNew; size_t i; };
      std::vector<Ref> mine;
      for (size_t i = 0; i < open_.size(); ++i)
        if (open_[i].machine == name && open_[i].sequence == sid) mine.push_back({false, i});
      std::sort(mine.begin(), mine.end(), [&](const Ref& a, const Ref& b) {
        const Open& x = open_[a.i];
        const Open& y = open_[b.i];
        return std::tie(x.open.step, x.rank, x.activator) < std::tie(y.open.step, y.rank, y.activator);
      });
      for (size_t i = firstNew; i < opened.size(); ++i) mine.push_back({true, i});
      for (const Ref& ref : mine) {
        Open& kl = ref.isNew ? opened[ref.i] : open_[ref.i];
        Touch t;
        t.openIndex = ref.i;
        t.isNew = ref.isNew;
        t.machine = name;
        t.sequence = sid;
        t.openStep = kl.open.step;
        t.rank = kl.rank;
        t.activator = kl.activator;
        t.startHeld = kl.held;
        std::set<std::string> next;
        std::string completedBy;
        std::string firstFailed;
        for (const auto& e : kl.held) {
          auto eit = events.find(e);
          if (eit == events.end()) continue;
          const RealityEvent& ev = eit->second;
          if (matched.count(e)) {
            kl.path.push_back(pathEntry(ev));
            if (kl.path.back().milestone) ++t.milestones;
            if (ev.next_vector_ids().empty()) {
              if (completedBy.empty()) completedBy = e;
              continue;
            }
            for (const auto& n : ev.next_vector_ids()) {
              if (n == e) {
                if (ev.isInitial) continue;  // an initial event that lists itself: no re-entry
                if (isActive(n)) next.insert(n);  // a dwell: re-activated, still this K-line's
                continue;
              }
              if (activated.count(n) || isInitialEv(n)) {
                // A successor this K-line activated, or an initial event it
                // re-enters (held, though nothing is activated).
                auto c = claimed.find(n);
                auto h = holder.find({name, sid, n});
                if (c != claimed.end() && c->second != kl.id) {
                  if (kl.refusedBy.empty()) kl.refusedBy = c->second;
                } else if (!activated.count(n) && h != holder.end() && h->second != kl.id) {
                  if (kl.refusedBy.empty()) kl.refusedBy = h->second;
                } else {
                  claimed[n] = ref.isNew ? "#new:" + std::to_string(ref.i) : kl.id;
                  next.insert(n);
                }
              } else {
                auto h = holder.find({name, sid, n});
                if (h != holder.end() && h->second != kl.id) {
                  if (kl.refusedBy.empty()) kl.refusedBy = h->second;
                } else if (h != holder.end()) {
                  next.insert(n);  // already this K-line's
                }
              }
            }
            // An event with outputs that is Active after it matches (a milestone):
            // only when a matched event passed it Active again, its own self-loop
            // included (RealityEngine_CI#1028).
            if (!ev.output_vectors().empty() && isActive(e)) next.insert(e);
          } else if (firstFailed.empty()) {
            firstFailed = e;
          }
        }
        if (!completedBy.empty()) {
          t.closeOutcome = "completed";
          sustain_.push_back({"", name, sid, completedBy, k});  // id filled when ticked
          t.sustainThrough = k;
        } else if (next.empty()) {
          if (!kl.refusedBy.empty()) {
            t.closeOutcome = "subsumed";
            t.subsumedBy = kl.refusedBy;
          } else {
            t.closeOutcome = "abandoned";
            const std::string e = firstFailed.empty() ? *kl.held.begin() : firstFailed;
            t.difference = difference_of(events.at(e), input, inRegion);
          }
        } else if (k - kl.open.step + 1 >= kl.maxSpan) {
          // Flow returning from another machine closes nothing: it splices
          // (SURFACE_SPEC "Splices", RealityEngine_CI#1103).
          t.closeOutcome = "windowed";
          t.carry = static_cast<int>(nextCarries.size());
          nextCarries.push_back({"episode", name, sid, "continuation", "", next});
        }
        kl.held = std::move(next);
        if (!ref.isNew && !t.closeOutcome.empty()) stillOpen[ref.i] = false;
        touches.push_back(std::move(t));
      }

      // Sustains of this sequence.
      for (auto& s : sustain_) {
        if (s.machine != name || s.sequence != sid || s.id.empty()) continue;
        if (matched.count(s.event)) {
          s.through = k;
        } else {
          Touch t;
          t.machine = name;
          t.sequence = sid;
          t.sustainEndOf = s.id;
          t.sustainThrough = s.through;
          auto c = closed_.find(s.id);
          t.openStep = c != closed_.end() ? c->second.openStep : s.through;
          touches.push_back(std::move(t));
          s.through = -1;  // removed below
        }
      }

      // 4. Departures: an initial event no K-line holds matched.
      std::set<std::string> heldNow;
      for (const auto& kl : open_) if (kl.machine == name && kl.sequence == sid) heldNow.insert(kl.held.begin(), kl.held.end());
      for (size_t i = firstNew; i < opened.size(); ++i) heldNow.insert(opened[i].held.begin(), opened[i].held.end());
      for (const auto& [eid, ev] : events) {
        if (!ev.isInitial || !matched.count(eid)) continue;
        if (preHeld.count(eid)) continue;  // held before this step: it advanced that K-line
        bool sustaining = false;
        for (const auto& s : sustain_)
          if (s.machine == name && s.sequence == sid && s.event == eid && s.through == k) sustaining = true;
        if (sustaining) continue;
        Open kl = newOpen(name, m, sid, "departure", eid);
        kl.path.push_back(pathEntry(ev));
        Touch t;
        t.isNew = true;
        t.machine = name;
        t.sequence = sid;
        t.openStep = k;
        t.rank = 3;
        t.activator = eid;
        t.startHeld = {eid};
        if (kl.path.back().milestone) ++t.milestones;
        if (ev.next_vector_ids().empty()) {
          t.closeOutcome = "completed";  // a one-event sequence opens and completes
          sustain_.push_back({"", name, sid, eid, k});
          t.sustainThrough = k;
        } else {
          for (const auto& n : ev.next_vector_ids()) {
            if (n == eid) continue;  // an initial event that lists itself
            if ((activated.count(n) || (isInitialEv(n) && !heldNow.count(n))) && !claimed.count(n)) {
              claimed[n] = "#new";
              kl.held.insert(n);
            }
          }
          if (kl.held.empty()) continue;  // no successor activated: no departure
        }
        t.openIndex = opened.size();
        opened.push_back(std::move(kl));
        touches.push_back(std::move(t));
      }
    }
    // ── Flow windows (phase 2), per machine, after its sequences ──
    {
      const RegionMapping outRegion = m->perceptualMapping ? m->perceptualMapping->output : RegionMapping{};
      std::sort(machineMatched.begin(), machineMatched.end());
      bool atRest = !finalMatched;
      for (const auto& a : current_[name]) {
        auto sq = m->sequence_map().find(a.sequence);
        if (sq == m->sequence_map().end()) continue;
        auto ev = sq->second.event_map().find(a.event);
        if (ev != sq->second.event_map().end() && !ev->second.isInitial) atRest = false;
      }
      const auto curIn = cells_in(rec.isre, inRegion);
      const auto curOut = cells_in(rec.osre, outRegion);
      const Rest rest = rest_.count(name) ? rest_.at(name) : Rest{};
      size_t fi = SIZE_MAX;
      bool fNew = false;
      for (size_t i = 0; i < open_.size(); ++i)
        if (open_[i].kind == "flow" && open_[i].machine == name && stillOpen[i]) fi = i;
      auto flowOpen = [&](const std::string& reason) {
        Open kl = newOpen(name, m, "", reason, "");
        kl.kind = "flow";
        kl.rank = 0;
        kl.quietSteps = controls_.quietSteps;
        kl.rest = rest.step;
        kl.restIn = rest.in;
        kl.restOut = rest.out;
        opened.push_back(std::move(kl));
        fi = opened.size() - 1;
        fNew = true;
      };
      if (fi == SIZE_MAX)
        for (const auto& c : carries)
          if (c.kind == "flow" && c.machine == name) {
            flowOpen("continuation");
            opened[fi].continues = c.continues;
            break;
          }
      if (fi == SIZE_MAX && controls_.flowCapture &&
          (deviation(curIn, rest.in) != 0 || deviation(curOut, rest.out) != 0 || !atRest))
        flowOpen("departure");
      if (fi != SIZE_MAX) {
        Open& fl = fNew ? opened[fi] : open_[fi];
        for (const auto& [sq, e] : machineMatched) {
          const RealityEvent& ev = m->sequence_map().at(sq).event_map().at(e);
          PathEntry p;
          p.sequence = sq;
          p.event = e;
          p.step = k;
          p.milestone = !ev.output_vectors().empty() && !ev.next_vector_ids().empty();
          Json::Array outs;
          for (const auto& o : ev.output_vectors()) outs.push_back(vector_json(o.vector));
          p.outputs = outs;
          fl.path.push_back(std::move(p));
        }
        const StepRecord* prev = record_for(k - 1);
        const bool quiet = atRest && prev && cells_in(prev->isre, inRegion) == curIn &&
                           cells_in(prev->osre, outRegion) == curOut;
        fl.quiet = quiet ? fl.quiet + 1 : 0;
        Touch t;
        t.isFlow = true;
        t.isNew = fNew;
        t.openIndex = fi;
        t.machine = name;
        t.openStep = fl.open.step;
        t.rank = 0;
        if (fl.quiet >= fl.quietSteps) {
          t.closeOutcome = "quiescent";
          rest_[name] = Rest{k, curIn, curOut};  // the machine settled here (reading 15)
        } else if (k - fl.open.step + 1 >= fl.maxSpan) {
          t.closeOutcome = "windowed";
          t.carry = static_cast<int>(nextCarries.size());
          Carry c;
          c.kind = "flow";
          c.machine = name;
          c.reason = "continuation";
          nextCarries.push_back(std::move(c));
        }
        if (!fNew && !t.closeOutcome.empty()) stillOpen[fi] = false;
        touches.push_back(std::move(t));
      }
    }
  }
  sustain_.erase(std::remove_if(sustain_.begin(), sustain_.end(), [](const Sustain& s) { return s.through < 0; }),
                 sustain_.end());

  ring_.push_back(std::move(rec));
  StepRecord& now = ring_.back();

  // 5. Interest: step k on every K-line whose span covers it.
  auto addInterest = [&](Open& kl) {
    ++kl.histIsre[deviation(cells_in(now.isre, kl.input), kl.restIn)];
    ++kl.histOsre[deviation(cells_in(now.osre, kl.output), kl.restOut)];
  };
  for (auto& t : touches) {
    if (!t.sustainEndOf.empty()) continue;
    addInterest(t.isNew ? opened[t.openIndex] : open_[t.openIndex]);
  }

  // Splices (SURFACE_SPEC "Splices", RealityEngine_CI#1103). K_i, which
  // asserted cell c = v at k - 1 (v not -1), splices into K_j, on another CES
  // of the same machine or of any other machine, when an event K_j held or opened on at the start of k reads c
  // (its element there is not -1) and the fold placed v there (ISRE_k[c] = v).
  // One splice per pair, at the first step it qualifies; it mutates neither.
  const StepRecord* before = record_for(k - 1);
  auto find_splices = [&](Open& kj, const std::set<std::string>& startHeld) {
    if (!before || startHeld.empty()) return;
    auto mit = byName.find(kj.machine);
    if (mit == byName.end()) return;
    auto sq = mit->second->sequence_map().find(kj.sequence);
    if (sq == mit->second->sequence_map().end()) return;
    const auto isre = cells_in(now.isre, kj.input);
    struct Found { std::string machine, sequence; std::map<int, double> cells; };
    std::map<std::string, Found> found;  // from -> its CES and cells
    for (const auto& op : before->ops) {
      for (size_t i = 0; i < op.values.size() && i < static_cast<size_t>(op.region.length); ++i) {
        const double v = op.values[i];
        if (v == -1) continue;
        const int c = op.region.offset + static_cast<int>(i);
        if (c < kj.input.offset || c >= kj.input.offset + kj.input.length) continue;
        auto at = isre.find(c);
        if ((at == isre.end() ? 0.0 : at->second) != v) continue;  // the fold did not place it
        bool read = false;
        for (const auto& e : startHeld) {
          auto ev = sq->second.event_map().find(e);
          if (ev == sq->second.event_map().end()) continue;
          const size_t idx = static_cast<size_t>(c - kj.input.offset);
          if (idx < ev->second.elements.size() && ev->second.elements[idx].value != -1) read = true;
        }
        if (!read) continue;
        for (const auto& sid : op.sequenceIds) {
          // The same CES feeding itself is a star inside the member, never a splice.
          if (op.machine == kj.machine && sid == kj.sequence) continue;
          auto a = before->asserted.find({op.machine, sid});
          if (a == before->asserted.end()) continue;
          Found& f = found[a->second];
          f.machine = op.machine;
          f.sequence = sid;
          f.cells[c] = v;
        }
      }
    }
    for (auto& [from, f] : found) {
      if (from == kj.id) continue;
      bool seen = false;
      for (const auto& sp : kj.spliced) if (sp.from == from) seen = true;
      auto ai = asserters_.find(from);
      if (seen || ai == asserters_.end()) continue;
      Splice sp;
      sp.from = from;
      sp.fromMachine = f.machine;
      sp.fromSequence = f.sequence;
      sp.fromDomain = domains_.count(f.machine) ? domains_.at(f.machine) : "";
      sp.step = k;
      sp.cells = f.cells;
      sp.fromOpen = ai->second.open;
      for (const auto& p : ai->second.path) if (p.step <= k - 1) sp.prefix.push_back(p);
      kj.spliced.push_back(std::move(sp));
    }
  };

  // ── Ticks, in record order ──
  // A machine's flow K-line comes after its episode K-lines (reading 20).
  std::stable_sort(touches.begin(), touches.end(), [](const Touch& a, const Touch& b) {
    return std::tie(a.machine, a.isFlow, a.sequence, a.openStep, a.rank, a.activator) <
           std::tie(b.machine, b.isFlow, b.sequence, b.openStep, b.rank, b.activator);
  });
  std::vector<Json> lines;
  auto refOpen = [&](const Touch& t) -> Open& { return t.isNew ? opened[t.openIndex] : open_[t.openIndex]; };
  for (size_t ti = 0; ti < touches.size(); ++ti) {
    Touch& t = touches[ti];
    if (!t.sustainEndOf.empty()) {
      const long long l = tick_();
      lines.push_back(Json::Object{{"format", "re-kline-event/1"}, {"kline", t.sustainEndOf}, {"event", "sustain-end"},
                                   {"through", static_cast<double>(t.sustainThrough)},
                                   {"at", stamp(l, k, v.commit).json()}});
      delta_.sustainEnded.emplace_back(t.sustainEndOf);
      continue;
    }
    Open& kl = refOpen(t);
    if (t.isFlow) {
      // A flow K-line: the episodes of its machine that opened on this step,
      // ticked already (readings 19 and 20). It never splices.
      if (t.isNew) {
        kl.open.lamport = tick_();
        kl.id = instance_ + ":" + std::to_string(kl.open.lamport);
      }
      for (size_t j = 0; j < ti; ++j)
        if (!touches[j].isFlow && touches[j].isNew && touches[j].sustainEndOf.empty() && touches[j].machine == t.machine &&
            touches[j].openStep == k)
          kl.episodes.push_back(refOpen(touches[j]).id);
    } else if (t.isNew) {
      kl.open.lamport = tick_();
      kl.id = instance_ + ":" + std::to_string(kl.open.lamport);
    }
    if (!t.isFlow) find_splices(kl, t.startHeld);
    if (t.isNew) {
      delta_.opened.push_back(Json::Object{
          {"id", kl.id},
          {"focal", Json::Object{{"machine", kl.machine},
                                 {"sequence", kl.kind == "flow" ? Json(nullptr) : Json(kl.sequence)}}},
          {"open", Json::Object{{"step", static_cast<double>(kl.open.step)}, {"reason", kl.reason}}},
          {"continues", kl.continues.empty() ? Json(nullptr) : Json(kl.continues)}});
    }
    for (int i = 0; i < t.milestones; ++i) tick_();
    // The pair of this step, projected onto the focal machine (shutdown record).
    {
      Json::Array contribs;
      for (const auto& op : now.ops)
        if (op.machine == kl.machine)
          contribs.push_back(Json::Object{{"machine", op.machine},
                                          {"region", Json::Object{{"offset", static_cast<double>(op.region.offset)},
                                                                  {"length", static_cast<double>(op.region.length)}}},
                                          {"values", vector_json(op.values)}});
      kl.focalPairs.array().push_back(Json::Object{{"stepNumber", static_cast<double>(k)},
                                                   {"isre", entry_json(now.isre, {kl.input})},
                                                   {"osre", entry_json(now.osre, {kl.output})},
                                                   {"contributions", contribs}});
    }
    if (!t.closeOutcome.empty()) {
      const Stamp close = stamp(tick_(), k, v.commit);
      if (t.closeOutcome == "completed") {
        for (auto& s : sustain_)
          if (s.id.empty() && s.machine == kl.machine && s.sequence == kl.sequence) { s.id = kl.id; break; }
      }
      closed_[kl.id] = {kl.machine, kl.sequence, kl.open.step, k};
      // A K-line refused by one that opened on this step names it by its id,
      // assigned already: the claimer comes first in record order.
      if (t.subsumedBy.rfind("#new:", 0) == 0) t.subsumedBy = opened[std::stoul(t.subsumedBy.substr(5))].id;
      lines.push_back(build_record(kl, t.closeOutcome, nullptr, close, t.difference, t.subsumedBy,
                                   t.sustainThrough, true));
      append_splices(lines, kl, t.closeOutcome, close);
      delta_.closed.push_back(Json::Object{
          {"id", kl.id}, {"outcome", t.closeOutcome}, {"reason", nullptr},
          {"close", Json::Object{{"step", static_cast<double>(k)}}},
          {"difference", t.difference},
          {"subsumedBy", t.subsumedBy.empty() ? Json(nullptr) : Json(t.subsumedBy)}});
      if (t.carry >= 0) {
        Carry& c = nextCarries[static_cast<size_t>(t.carry)];
        c.continues = kl.id;
      }
    }
  }
  // What asserted this step: contributor and feed searches at later steps read it.
  for (auto& t : touches) {
    if (!t.sustainEndOf.empty()) continue;
    Open& kl = refOpen(t);
    if (t.milestones > 0 || t.closeOutcome == "completed") now.asserted[{kl.machine, kl.sequence}] = kl.id;
  }
  for (const auto& s : sustain_)
    if (s.through == k && !s.id.empty()) now.asserted[{s.machine, s.sequence}] = s.id;
  delta_.asserted = now.asserted;
  // What each K-line that asserted at k was then: a splice from it at k + 1
  // takes its open and its path through k (it may have closed at k, or be
  // sustaining after an earlier completion).
  {
    std::map<std::string, Asserter> next;
    for (const auto& [key, id] : now.asserted) {
      if (next.count(id)) continue;
      bool found = false;
      for (auto& t : touches) {
        if (!t.sustainEndOf.empty()) continue;
        const Open& kl = refOpen(t);
        if (kl.id == id) { next[id] = {kl.open, kl.path}; found = true; break; }
      }
      if (!found)
        if (auto it = asserters_.find(id); it != asserters_.end()) next[id] = it->second;
    }
    asserters_ = std::move(next);
  }

  // Keep what is still open.
  std::vector<Open> keep;
  for (size_t i = 0; i < open_.size(); ++i) if (stillOpen[i]) keep.push_back(std::move(open_[i]));
  for (auto& t : touches)
    if (t.isNew && t.sustainEndOf.empty() && t.closeOutcome.empty()) keep.push_back(std::move(opened[t.openIndex]));
  open_ = std::move(keep);
  carries_ = std::move(nextCarries);

  lastStep_ = k;
  lastCommit_ = v.commit;
  persist_step(lines);
  trim_ring();
}

namespace {

Json strings_json(const std::vector<std::string>& v) {
  Json::Array a;
  for (const auto& x : v) a.emplace_back(x);
  return a;
}
Json cells_json(const std::map<int, double>& m) {
  Json::Array a;
  for (const auto& [i, x] : m) a.push_back(Json::Array{static_cast<double>(i), x});
  return a;
}
Json hist_json(const std::map<long, long>& m) {
  Json::Array a;
  for (const auto& [d, n] : m) a.push_back(Json::Array{static_cast<double>(d), static_cast<double>(n)});
  return a;
}

}  // namespace

Json Tracker::path_entry_json(const PathEntry& p) {
  Json::Object o{{"event", p.event}, {"step", static_cast<double>(p.step)}, {"milestone", p.milestone}, {"outputs", p.outputs}};
  if (!p.sequence.empty()) o["sequence"] = p.sequence;  // a flow K-line's (reading 18)
  return o;
}

void Tracker::append_splices(std::vector<Json>& lines, const Open& kj, const std::string& outcome,
                             const Stamp& close) {
  std::vector<const Splice*> order;
  for (const auto& sp : kj.spliced) order.push_back(&sp);
  std::sort(order.begin(), order.end(), [](const Splice* a, const Splice* b) {
    return std::tie(a->step, a->from) < std::tie(b->step, b->from);
  });
  for (const Splice* sp : order) {
    Json::Array path;
    for (const auto& p : sp->prefix) path.push_back(path_entry_json(p));
    for (const auto& p : kj.path) if (p.step >= sp->step) path.push_back(path_entry_json(p));
    Json open = sp->fromOpen.json();
    open.object()["reason"] = "splice";
    // The machine change at the splice point (owner, 2026-12-20): another CES
    // of the same machine, another machine of the same domain, or another domain.
    const std::string intoDomain = domains_.count(kj.machine) ? domains_.at(kj.machine) : "";
    const std::string change = sp->fromMachine == kj.machine ? "sequence"
                               : sp->fromDomain == intoDomain ? "machine" : "domain";
    auto domainJson = [](const std::string& d) { return d.empty() ? Json(nullptr) : Json(d); };
    const long long lamport = tick_();
    lines.push_back(Json::Object{
      {"format", "re-kline/4"},
      {"id", instance_ + ":" + std::to_string(lamport)},
      {"kind", "splice"},
      {"corpus", Json::Object{{"algorithm", "sha256/resident-declared-v1"}, {"fingerprint", fingerprint_}}},
      {"focal", Json::Object{{"machine", kj.machine}, {"sequence", kj.sequence}}},
      {"outcome", outcome},
      {"open", open},
      {"close", close.json()},
      {"splice", Json::Object{
        {"step", static_cast<double>(sp->step)},
        {"cells", cells_json(sp->cells)},
        {"change", change},
        {"from", Json::Object{{"kline", sp->from}, {"machine", sp->fromMachine}, {"sequence", sp->fromSequence},
                              {"domain", domainJson(sp->fromDomain)}}},
        {"into", Json::Object{{"kline", kj.id}, {"machine", kj.machine}, {"sequence", kj.sequence},
                              {"domain", domainJson(intoDomain)}}}}},
      {"path", path}});
  }
}

Json Tracker::build_record(const Open& k, const std::string& outcome, const Json& reason, const Stamp& close,
                           const Json& difference, const std::string& subsumedBy, long sustainThrough,
                           bool ringAvailable) const {
  std::vector<std::string> scope{k.machine};
  Json::Array contributors;
  bool truncated = false;
  std::vector<RegionMapping> inputs{k.input}, outputs{k.output};
  Json pairs = k.focalPairs;
  Json activeBefore = k.focalActiveBefore;
  Json heldBefore = k.focalHeldBefore;
  Json activeAfter = Json::Array{};
  Json::Array shared;
  Json out = Json::Object{{"outputVector", nullptr}, {"mergedOutputVector", nullptr}};

  if (ringAvailable) {
    // Contributors through the recorded OSRE(m), hop by hop.
    struct Frontier { std::string machine; long from, to; };
    std::vector<Frontier> frontier{{k.machine, k.open.step, close.step}};
    std::set<std::string> seen{k.id};
    std::vector<std::tuple<int, std::string, long, std::string>> found;  // hops, machine, openStep, id
    for (int hop = 1; !frontier.empty(); ++hop) {
      std::vector<Frontier> next;
      for (const auto& f : frontier) {
        const StepRecord* any = record_for(f.to);
        RegionMapping region = f.machine == k.machine ? k.input : RegionMapping{};
        if (f.machine != k.machine && any) {
          auto r = any->regions.find(f.machine);
          if (r != any->regions.end()) region = r->second.first;
        }
        for (long s = f.from; s <= f.to; ++s) {
          const StepRecord* prev = record_for(s - 1);
          if (!prev) {
            if (s - 1 >= 0) truncated = true;  // the ring no longer holds it
            continue;
          }
          for (const auto& op : prev->ops) {
            if (op.machine == f.machine || !overlaps(op.region, region)) continue;
            for (const auto& sq : op.sequenceIds) {
              auto a = prev->asserted.find({op.machine, sq});
              if (a == prev->asserted.end() || seen.count(a->second)) continue;
              if (hop > controls_.feedbackHops) { truncated = true; continue; }
              seen.insert(a->second);
              long from = s - 1, to = s - 1;
              if (auto c = closed_.find(a->second); c != closed_.end()) { from = c->second.openStep; to = c->second.closeStep; }
              found.emplace_back(hop, op.machine, from, a->second);
              next.push_back({op.machine, from, to});
            }
          }
        }
      }
      frontier = std::move(next);
    }
    std::sort(found.begin(), found.end());
    for (const auto& [hops, machine, openStep, id] : found) {
      contributors.push_back(Json::Object{{"kline", id}, {"machine", machine}, {"hops", static_cast<double>(hops)}});
      scope.push_back(machine);
    }
    std::sort(scope.begin(), scope.end());
    scope.erase(std::unique(scope.begin(), scope.end()), scope.end());

    // Regions of the scope, as they stood at close.
    const StepRecord* last = record_for(close.step);
    inputs.clear();
    outputs.clear();
    std::set<std::string> inScope(scope.begin(), scope.end());
    if (last) {
      for (const auto& name : scope) {
        auto r = last->regions.find(name);
        if (r == last->regions.end()) continue;
        inputs.push_back(r->second.first);
        if (r->second.second) outputs.push_back(*r->second.second);
      }
      // Output cells shared with a machine outside the scope.
      std::set<int> cells;
      for (const auto& o : outputs)
        for (const auto& [name, rg] : last->regions) {
          if (inScope.count(name) || !rg.second) continue;
          const RegionMapping& x = *rg.second;
          for (int c = std::max(o.offset, x.offset); c < std::min(o.offset + o.length, x.offset + x.length); ++c) cells.insert(c);
        }
      for (int c : cells) shared.emplace_back(static_cast<double>(c));
    }
    Json::Array ps;
    for (long s = k.open.step; s <= close.step; ++s) {
      const StepRecord* r = record_for(s);
      if (!r) continue;
      std::vector<const Op*> ops;
      for (const auto& op : r->ops) if (inScope.count(op.machine)) ops.push_back(&op);
      std::sort(ops.begin(), ops.end(), [](const Op* a, const Op* b) {
        if (a->region.offset != b->region.offset) return a->region.offset < b->region.offset;
        return a->machine < b->machine;
      });
      Json::Array contribs;
      for (const Op* op : ops)
        contribs.push_back(Json::Object{{"machine", op->machine},
                                        {"region", Json::Object{{"offset", static_cast<double>(op->region.offset)},
                                                                {"length", static_cast<double>(op->region.length)}}},
                                        {"values", vector_json(op->values)}});
      ps.push_back(Json::Object{{"stepNumber", static_cast<double>(s)}, {"isre", entry_json(r->isre, inputs)},
                                {"osre", entry_json(r->osre, outputs)}, {"contributions", contribs}});
    }
    if (!ps.empty()) pairs = ps;
    std::vector<ActiveEntry> before, after;
    for (const auto& name : scope) {
      auto b = active_at(name, k.open.step - 1);
      before.insert(before.end(), b.begin(), b.end());
      auto a = active_at(name, close.step);
      after.insert(after.end(), a.begin(), a.end());
    }
    activeBefore = actives_json(before);
    activeAfter = actives_json(after);
    heldBefore = held_at(std::set<std::string>(scope.begin(), scope.end()), k.open.step - 1);
  } else {
    truncated = true;  // the ring did not survive: scope is the focal machine alone
  }

  Json::Array path;
  for (const auto& p : k.path)
    path.push_back(path_entry_json(p));
  Json::Array scopeJson;
  for (const auto& s : scope) scopeJson.emplace_back(s);
  const bool completed = outcome == "completed";
  Json open = k.open.json();
  open.object()["reason"] = k.reason;
  auto histogram = [](const std::map<long, long>& h) {
    Json::Array out;
    for (const auto& [d, steps] : h) out.push_back(Json::Array{static_cast<double>(d), static_cast<double>(steps)});
    return out;
  };
  Json rec = Json::Object{
    {"format", "re-kline/4"},
    {"id", k.id},
    {"kind", k.kind},
    {"corpus", Json::Object{{"algorithm", "sha256/resident-declared-v1"}, {"fingerprint", fingerprint_}}},
    {"focal", Json::Object{{"machine", k.machine}, {"sequence", k.kind == "flow" ? Json(nullptr) : Json(k.sequence)}}},
    {"outcome", outcome},
    {"reason", reason},
    {"open", open},
    {"continues", k.continues.empty() ? Json(nullptr) : Json(k.continues)},
    {"episodes", strings_json(k.episodes)},
    {"interest", Json::Object{{"rest", k.rest < 0 ? Json(nullptr) : Json(static_cast<double>(k.rest))},
                              {"isre", histogram(k.histIsre)}, {"osre", histogram(k.histOsre)}}},
    {"window", Json::Object{{"maxSpan", static_cast<double>(k.maxSpan)},
                            {"quietSteps", k.kind == "flow" ? Json(static_cast<double>(k.quietSteps)) : Json(nullptr)}}},
    {"close", close.json()},
    {"path", path},
    {"difference", difference},
    {"subsumedBy", subsumedBy.empty() ? Json(nullptr) : Json(subsumedBy)},
    {"sustain", Json::Object{{"through", static_cast<double>(completed ? sustainThrough : close.step)}, {"ended", !completed}}},
    {"scope", scopeJson},
    {"contributors", contributors},
    {"feedbackTruncated", truncated},
    {"sharedCells", shared},
    {"activeBefore", activeBefore},
    {"heldBefore", heldBefore},
    {"activeAfter", activeAfter},
    {"pairs", pairs},
    {"outputs", out}};
  fold_runs(rec);
  return rec;
}

namespace {

// A pair as a run compares it: its step number removed, inside its entries too.
std::string pair_key(Json p) {
  p.object().erase("stepNumber");
  p.object().erase("repeat");
  for (const char* side : {"isre", "osre"})
    if (p.at(side).is_object()) p.object()[side].object().erase("stepNumber");
  return jcs(p);
}

}  // namespace

void fold_runs(Json& record) {
  // Path entries by step, in order; each step's group is compared whole.
  std::map<long, Json::Array> groups;
  for (const auto& e : record.at("path").array()) {
    Json x = e;
    x.object().erase("repeat");
    groups[static_cast<long>(x.at("step").as_number())].push_back(x);
  }
  auto group_key = [&](long step) {
    Json::Array g;
    auto it = groups.find(step);
    if (it != groups.end())
      for (Json x : it->second) { x.object().erase("step"); g.push_back(x); }
    return jcs(Json(g));
  };
  Json::Array pairsOut, pathOut;
  std::map<long, long> repeatOf;  // run's first step -> repeat
  long runStart = -1, prevStep = -2;
  std::string prevKey;
  bool prevEmpty = true;
  std::set<long> folded;
  for (Json p : record.at("pairs").array()) {
    const long s = static_cast<long>(p.at("stepNumber").as_number());
    const bool empty = !groups.count(s);
    const std::string key = group_key(s) + "|" + pair_key(p);
    if (runStart >= 0 && s == prevStep + 1 && key == prevKey && empty == prevEmpty) {
      ++repeatOf[runStart];
      folded.insert(s);
      pairsOut.back().object()["repeat"] = static_cast<double>(repeatOf[runStart]);
    } else {
      runStart = s;
      repeatOf[s] = 0;
      p.object()["repeat"] = 0.0;
      pairsOut.push_back(p);
    }
    prevStep = s;
    prevKey = key;
    prevEmpty = empty;
  }
  for (auto& [step, entries] : groups) {
    if (folded.count(step)) continue;
    const double r = repeatOf.count(step) ? static_cast<double>(repeatOf[step]) : 0.0;
    for (auto e : entries) { e.object()["repeat"] = r; pathOut.push_back(e); }
  }
  record.object()["pairs"] = pairsOut;
  record.object()["path"] = pathOut;
}

void Tracker::on_reset() {
  begin_if_pending();
  if (!controls_.capture) return;
  std::vector<Json> lines;
  std::vector<std::pair<std::tuple<std::string, std::string, long>, size_t>> order;
  for (size_t i = 0; i < open_.size(); ++i) order.push_back({{open_[i].machine, open_[i].sequence, open_[i].open.step}, i});
  std::sort(order.begin(), order.end());
  for (const auto& [_, i] : order) {
    const Stamp close = stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_);
    closed_[open_[i].id] = {open_[i].machine, open_[i].sequence, open_[i].open.step, close.step};
    lines.push_back(build_record(open_[i], "interrupted", "reset", close, nullptr, "", close.step, true));
    append_splices(lines, open_[i], "interrupted", close);
  }
  std::sort(sustain_.begin(), sustain_.end(), [](const Sustain& a, const Sustain& b) {
    return std::tie(a.machine, a.sequence, a.id) < std::tie(b.machine, b.sequence, b.id);
  });
  for (const auto& s : sustain_)
    lines.push_back(Json::Object{{"format", "re-kline-event/1"}, {"kline", s.id}, {"event", "sustain-end"},
                                 {"through", static_cast<double>(s.through)},
                                 {"at", stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_).json()}});
  open_.clear();
  sustain_.clear();
  carries_.clear();
  asserters_.clear();
  rest_.clear();  // every machine's rest is the zero pair again (reading 15)
  persist_step(lines);
  ring_.clear();
  baseline_.clear();
  baselineHeld_.clear();
  current_.clear();
  baselineSet_ = false;
  lastStep_ = -1;
}

void Tracker::on_machine_removed(const std::string& machineName) {
  begin_if_pending();
  if (!controls_.capture) return;
  std::vector<Json> lines;
  std::vector<Open> keep;
  std::vector<Open> gone;
  for (auto& kl : open_) (kl.machine == machineName ? gone : keep).push_back(std::move(kl));
  std::sort(gone.begin(), gone.end(), [](const Open& a, const Open& b) {
    return std::tie(a.sequence, a.open.step) < std::tie(b.sequence, b.open.step);
  });
  for (const auto& kl : gone) {
    const Stamp close = stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_);
    closed_[kl.id] = {kl.machine, kl.sequence, kl.open.step, close.step};
    lines.push_back(build_record(kl, "interrupted", "machine-removed", close, nullptr, "", close.step, true));
    append_splices(lines, kl, "interrupted", close);
  }
  open_ = std::move(keep);
  std::vector<Sustain> sk;
  for (const auto& s : sustain_) {
    if (s.machine != machineName) { sk.push_back(s); continue; }
    lines.push_back(Json::Object{{"format", "re-kline-event/1"}, {"kline", s.id}, {"event", "sustain-end"},
                                 {"through", static_cast<double>(s.through)},
                                 {"at", stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_).json()}});
  }
  sustain_ = std::move(sk);
  carries_.erase(std::remove_if(carries_.begin(), carries_.end(),
                                [&](const Carry& c) { return c.machine == machineName; }),
                 carries_.end());
  rest_.erase(machineName);
  current_.erase(machineName);
  persist_step(lines);
}

void Tracker::on_machine_redeployed(const std::string& machineName, const std::set<std::string>& changed,
                                    const std::set<std::string>& removed) {
  begin_if_pending();
  if (!controls_.capture || changed.empty()) return;
  const auto hit = [&](const std::string& m, const std::string& s) { return m == machineName && changed.count(s) > 0; };
  std::vector<Json> lines;
  std::vector<Open> keep;
  std::vector<Open> gone;
  for (auto& kl : open_) (hit(kl.machine, kl.sequence) ? gone : keep).push_back(std::move(kl));
  std::sort(gone.begin(), gone.end(), [](const Open& a, const Open& b) {
    return std::tie(a.sequence, a.open.step) < std::tie(b.sequence, b.open.step);
  });
  for (const auto& kl : gone) {
    const Stamp close = stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_);
    closed_[kl.id] = {kl.machine, kl.sequence, kl.open.step, close.step};
    lines.push_back(build_record(kl, "interrupted", "machine-redeployed", close, nullptr, "", close.step, true));
    append_splices(lines, kl, "interrupted", close);
  }
  open_ = std::move(keep);
  std::vector<Sustain> sk;
  for (const auto& s : sustain_) {
    if (!hit(s.machine, s.sequence)) { sk.push_back(s); continue; }
    lines.push_back(Json::Object{{"format", "re-kline-event/1"}, {"kline", s.id}, {"event", "sustain-end"},
                                 {"through", static_cast<double>(s.through)},
                                 {"at", stamp(tick_(), lastStep_ < 0 ? 0 : lastStep_, lastCommit_).json()}});
  }
  sustain_ = std::move(sk);
  carries_.erase(std::remove_if(carries_.begin(), carries_.end(),
                                [&](const Carry& c) { return hit(c.machine, c.sequence); }),
                 carries_.end());
  if (auto it = current_.find(machineName); it != current_.end()) {
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const ActiveEntry& e) { return removed.count(e.sequence) > 0; }),
               list.end());
  }
  persist_step(lines);
}

Json Tracker::checkpoint_json() const {
  Json::Array open;
  auto splices_json = [](const std::vector<Splice>& v) {
    Json::Array a;
    for (const auto& sp : v) {
      Json::Array prefix;
      for (const auto& p : sp.prefix) prefix.push_back(path_entry_json(p));
      a.push_back(Json::Object{{"from", sp.from}, {"fromMachine", sp.fromMachine}, {"fromSequence", sp.fromSequence},
                               {"fromDomain", sp.fromDomain}, {"step", static_cast<double>(sp.step)}, {"cells", cells_json(sp.cells)},
                               {"fromOpen", sp.fromOpen.json()}, {"prefix", prefix}});
    }
    return a;
  };
  for (const auto& kl : open_) {
    Json::Array held, path;
    for (const auto& e : kl.held) held.emplace_back(e);
    for (const auto& p : kl.path)
      path.push_back(path_entry_json(p));
    open.push_back(Json::Object{
      {"id", kl.id}, {"machine", kl.machine}, {"sequence", kl.sequence}, {"activator", kl.activator},
      {"open", kl.open.json()}, {"held", held}, {"path", path}, {"refusedBy", kl.refusedBy},
      {"focalPairs", kl.focalPairs}, {"focalActiveBefore", kl.focalActiveBefore},
      {"focalHeldBefore", kl.focalHeldBefore},
      {"focalActiveAfter", actives_json(current_.count(kl.machine) ? current_.at(kl.machine) : std::vector<ActiveEntry>{})},
      {"input", Json::Object{{"offset", static_cast<double>(kl.input.offset)}, {"length", static_cast<double>(kl.input.length)}}},
      {"output", Json::Object{{"offset", static_cast<double>(kl.output.offset)}, {"length", static_cast<double>(kl.output.length)}}},
      {"reason", kl.reason}, {"rank", static_cast<double>(kl.rank)},
      {"continues", kl.continues}, {"splices", splices_json(kl.spliced)},
      {"maxSpan", static_cast<double>(kl.maxSpan)}, {"rest", static_cast<double>(kl.rest)},
      {"restIn", cells_json(kl.restIn)}, {"restOut", cells_json(kl.restOut)},
      {"histIsre", hist_json(kl.histIsre)}, {"histOsre", hist_json(kl.histOsre)},
      {"kind", kl.kind}, {"quietSteps", static_cast<double>(kl.quietSteps)}, {"quiet", static_cast<double>(kl.quiet)},
      {"episodes", strings_json(kl.episodes)}});
  }
  Json::Array sustains;
  for (const auto& s : sustain_)
    sustains.push_back(Json::Object{{"id", s.id}, {"machine", s.machine}, {"sequence", s.sequence},
                                    {"event", s.event}, {"through", static_cast<double>(s.through)}});
  return Json::Object{{"format", "re-kline-open/2"}, {"step", static_cast<double>(lastStep_)},
                      {"commit", static_cast<double>(lastCommit_)}, {"fingerprint", fingerprint_},
                      {"open", open}, {"sustain", sustains}};
}

void Tracker::persist_step(std::vector<Json>& lines) {
  store_.append(lines, fingerprint_, lastCommit_);
  store_.checkpoint(checkpoint_json());
  store_.enforce_budget(controls_);
}

void Tracker::recover() {
  auto cp = store_.read_checkpoint();
  if (!cp || !cp->is_object()) return;
  const long step = static_cast<long>(cp->at("step").as_number());
  const long long commit = static_cast<long long>(cp->at("commit").as_number());
  fingerprint_ = cp->at("fingerprint").as_string();
  lastStep_ = step;
  lastCommit_ = commit;
  std::vector<Json> lines;
  for (const auto& o : cp->at("open").array()) {
    Open kl;
    kl.id = o.at("id").as_string();
    kl.machine = o.at("machine").as_string();
    kl.sequence = o.at("sequence").as_string();
    kl.activator = o.at("activator").as_string();
    kl.open = Stamp::from(o.at("open"));
    for (const auto& p : o.at("path").array())
      kl.path.push_back({p.at("sequence").as_string(), p.at("event").as_string(),
                         static_cast<long>(p.at("step").as_number()), p.at("milestone").as_bool(), p.at("outputs")});
    if (o.at("kind").is_string()) kl.kind = o.at("kind").as_string();
    if (o.at("quietSteps").is_number()) kl.quietSteps = static_cast<int>(o.at("quietSteps").as_number());
    for (const auto& e : o.at("episodes").is_array() ? o.at("episodes").array() : Json::Array{})
      kl.episodes.push_back(e.as_string());
    kl.focalPairs = o.at("focalPairs");
    kl.focalActiveBefore = o.at("focalActiveBefore");
    // A checkpoint written before re-kline/4 has none (#1134).
    if (o.at("focalHeldBefore").is_array()) kl.focalHeldBefore = o.at("focalHeldBefore");
    // re-kline/2's window state; a re-kline-open/1 checkpoint has none.
    if (o.at("reason").is_string()) kl.reason = o.at("reason").as_string();
    if (o.at("continues").is_string()) kl.continues = o.at("continues").as_string();
    for (const auto& x : o.at("splices").is_array() ? o.at("splices").array() : Json::Array{}) {
      Splice sp;
      sp.from = x.at("from").as_string();
      sp.fromMachine = x.at("fromMachine").as_string();
      sp.fromSequence = x.at("fromSequence").as_string();
      sp.fromDomain = x.at("fromDomain").as_string("");
      sp.step = static_cast<long>(x.at("step").as_number());
      for (const auto& c : x.at("cells").array())
        sp.cells[static_cast<int>(c.array()[0].as_number())] = c.array()[1].as_number();
      sp.fromOpen = Stamp::from(x.at("fromOpen"));
      for (const auto& p : x.at("prefix").array())
        sp.prefix.push_back({p.at("sequence").as_string(), p.at("event").as_string(),
                             static_cast<long>(p.at("step").as_number()), p.at("milestone").as_bool(), p.at("outputs")});
      kl.spliced.push_back(std::move(sp));
    }
    if (o.at("maxSpan").is_number()) kl.maxSpan = static_cast<int>(o.at("maxSpan").as_number());
    if (o.at("rest").is_number()) kl.rest = static_cast<long>(o.at("rest").as_number());
    for (const auto& h : o.at("histIsre").is_array() ? o.at("histIsre").array() : Json::Array{})
      kl.histIsre[static_cast<long>(h.array()[0].as_number())] = static_cast<long>(h.array()[1].as_number());
    for (const auto& h : o.at("histOsre").is_array() ? o.at("histOsre").array() : Json::Array{})
      kl.histOsre[static_cast<long>(h.array()[0].as_number())] = static_cast<long>(h.array()[1].as_number());
    const Stamp close = stamp(tick_(), step, commit);
    Json rec = build_record(kl, "interrupted", "shutdown", close, nullptr, "", step, false);
    rec.object()["activeAfter"] = o.at("focalActiveAfter");
    lines.push_back(rec);
    append_splices(lines, kl, "interrupted", close);
  }
  for (const auto& s : cp->at("sustain").array()) {
    if (s.at("id").as_string().empty()) continue;
    lines.push_back(Json::Object{{"format", "re-kline-event/1"}, {"kline", s.at("id").as_string()},
                                 {"event", "sustain-end"}, {"through", s.at("through")},
                                 {"at", stamp(tick_(), step, commit).json()}});
  }
  open_.clear();
  sustain_.clear();
  persist_step(lines);
  lastStep_ = -1;  // the engine's step count starts over
}

void Tracker::start_capture() {
  pendingStart_ = false;
  open_.clear();
  sustain_.clear();
  carries_.clear();
  rest_.clear();
  asserters_.clear();
  baselineSet_ = false;
  closed_.clear();
  ring_.clear();
  baseline_.clear();
  current_.clear();
  lastStep_ = -1;
  controls_.capture = true;
  recover();
}

void Tracker::trim_ring() {
  long keepFrom = lastStep_ - std::max(1, ring_depth());
  for (const auto& kl : open_) keepFrom = std::min(keepFrom, kl.open.step - 1);
  while (!ring_.empty() && ring_.front().step < keepFrom) {
    for (auto& [name, list] : ring_.front().changed) baseline_[name] = std::move(list);
    baselineHeld_ = std::move(ring_.front().held);
    ring_.erase(ring_.begin());
  }
  // Closed K-lines are needed while their span is in the ring.
  for (auto it = closed_.begin(); it != closed_.end();) {
    if (it->second.closeStep < keepFrom - 1) it = closed_.erase(it);
    else ++it;
  }
}

// ── Routes' bodies ──────────────────────────────────────────────────────────

Json Tracker::open_json() const {
  std::vector<const Open*> list;
  for (const auto& kl : open_) list.push_back(&kl);
  std::sort(list.begin(), list.end(), [](const Open* a, const Open* b) {
    return std::tie(a->machine, a->sequence, a->open.step) < std::tie(b->machine, b->sequence, b->open.step);
  });
  Json::Array out;
  for (const Open* kl : list) {
    Json::Array path, held;
    for (const auto& p : kl->path)
      path.push_back(path_entry_json(p));
    for (const auto& e : kl->held) held.emplace_back(e);
    out.push_back(Json::Object{{"id", kl->id}, {"kind", kl->kind},
                               {"focal", Json::Object{{"machine", kl->machine},
                                                      {"sequence", kl->kind == "flow" ? Json(nullptr) : Json(kl->sequence)}}},
                               {"open", kl->open.json()}, {"path", path}, {"held", held}});
  }
  return Json::Object{{"commit", static_cast<double>(lastCommit_)}, {"open", out}};
}

Json Tracker::list(const std::optional<std::string>& outcome, const std::optional<std::string>& machine,
                   const std::optional<std::string>& sequence, long long since, int limit) const {
  ListFilter f;
  f.outcome = outcome;
  f.machine = machine;
  f.sequence = sequence;
  return list(f, since, limit);
}

Json Tracker::list(const ListFilter& f, long long since, int limit) const {
  limit = std::clamp(limit <= 0 ? 100 : limit, 1, 1000);
  std::vector<const Store::Meta*> sel;
  for (const auto& m : store_.records()) {
    if (m.closeCommit < since) continue;
    if (f.outcome && m.outcome != *f.outcome) continue;
    if (f.machine && m.machine != *f.machine) continue;
    if (f.sequence && m.sequence != *f.sequence) continue;
    if (f.kind && m.kind != *f.kind) continue;
    if (f.openReason && m.openReason != *f.openReason) continue;
    sel.push_back(&m);
  }
  // A page holds whole commits: it stops before the commit that would cross
  // `limit`, unless that commit is the page's first.
  Json::Array out;
  Json next = nullptr;
  size_t i = 0;
  while (i < sel.size()) {
    size_t j = i;
    while (j < sel.size() && sel[j]->closeCommit == sel[i]->closeCommit) ++j;
    if (!out.empty() && out.size() + (j - i) > static_cast<size_t>(limit)) {
      next = static_cast<double>(sel[i]->closeCommit);
      break;
    }
    for (size_t x = i; x < j; ++x) out.push_back(store_.record_at(*sel[x]));
    i = j;
    if (out.size() >= static_cast<size_t>(limit) && i < sel.size()) {
      next = static_cast<double>(sel[i]->closeCommit);
      break;
    }
  }
  return Json::Object{{"klines", out}, {"next", next}};
}

std::optional<Json> Tracker::get(const std::string& id) const { return store_.record(id); }

Json Tracker::stats() const { return store_.stats(controls_); }

std::string Tracker::export_bundle(const std::set<std::string>& outcomes, long long since,
                                   const std::set<std::string>& machines) {
  std::string body;
  size_t count = 0;
  std::set<std::string> segments;
  // One record format per bundle: an export that spans the format change
  // stops at it (reading 13), and the next carries on from there.
  std::string format;
  for (const auto& m : store_.records()) {
    if (m.closeCommit < since) continue;
    if (!outcomes.empty() && !outcomes.count(m.outcome)) continue;
    if (!machines.empty() && !machines.count(m.machine)) continue;
    if (format.empty()) format = m.format;
    else if (m.format != format) break;
    body += store_.raw_at(m) + "\n";
    ++count;
    for (const auto& e : store_.raw_events(m.id)) { body += e + "\n"; ++count; }
    segments.insert(m.segment);
  }
  const bool v1 = format == "re-kline/1";
  const std::string bundle = v1 ? "re-kline-bundle/1" : format == "re-kline/2" ? "re-kline-bundle/2"
                           : format == "re-kline/3" ? "re-kline-bundle/3" : "re-kline-bundle/4";
  Json::Object ctl{{"klineCapture", controls_.capture},
                   {"klineFeedbackHops", static_cast<double>(controls_.feedbackHops)},
                   {"klineStoreMaxBytes", static_cast<double>(controls_.storeMaxBytes)}};
  if (!v1) {
    ctl["klineMaxSpan"] = static_cast<double>(controls_.maxSpan);
    ctl["klineFlowCapture"] = controls_.flowCapture;
    ctl["klineQuietSteps"] = static_cast<double>(controls_.quietSteps);
  }
  Json header = Json::Object{
    {"format", bundle},
    {"source", Json::Object{{"instance", instance_}}},
    {"corpus", Json::Object{{"algorithm", "sha256/resident-declared-v1"}, {"fingerprint", fingerprint_}}},
    {"controls", ctl},
    {"count", static_cast<double>(count)},
    {"sha256", sha256_hex(body)}};
  store_.mark_exported(segments);
  return jcs(header) + "\n" + body;
}

}  // namespace reality::kline
