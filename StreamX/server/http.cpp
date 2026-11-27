#include "http.hpp"

#include <cstdlib>

#include "util.hpp"

namespace http {

std::string Request::header(const std::string& k) const {
  auto it = headers.find(lower(k));
  return it == headers.end() ? "" : it->second;
}

std::string Request::cookie(const std::string& k) const {
  for (const auto& part : split(header("cookie"), ';')) {
    std::string p = trim(part);
    size_t eq = p.find('=');
    if (eq != std::string::npos && p.substr(0, eq) == k) return p.substr(eq + 1);
  }
  return "";
}

std::string Request::query_param(const std::string& k) const {
  for (const auto& part : split(query, '&')) {
    size_t eq = part.find('=');
    if (eq != std::string::npos && part.substr(0, eq) == k) return part.substr(eq + 1);
  }
  return "";
}

bool Request::keep_alive() const {
  std::string c = lower(header("connection"));
  if (version == "HTTP/1.0") return c == "keep-alive";
  return c != "close";
}

ParseResult parse_request(const std::string& buf, size_t max_header, size_t max_body, bool headers_only) {
  ParseResult r;
  size_t he = buf.find("\r\n\r\n");
  if (he == std::string::npos) {
    r.status = buf.size() > max_header ? ParseStatus::TooLarge : ParseStatus::Incomplete;
    return r;
  }
  if (he > max_header) { r.status = ParseStatus::TooLarge; return r; }
  std::string head = buf.substr(0, he);

  size_t le = head.find("\r\n");
  std::string line = head.substr(0, le == std::string::npos ? head.size() : le);
  size_t s1 = line.find(' ');
  size_t s2 = s1 == std::string::npos ? s1 : line.find(' ', s1 + 1);
  if (s2 == std::string::npos) { r.status = ParseStatus::BadRequest; return r; }
  Request& q = r.req;
  q.method = line.substr(0, s1);
  q.target = line.substr(s1 + 1, s2 - s1 - 1);
  q.version = line.substr(s2 + 1);
  if (q.version != "HTTP/1.1" && q.version != "HTTP/1.0") { r.status = ParseStatus::BadRequest; return r; }
  if (q.target.empty() || q.target[0] != '/' || q.target.size() > 2048) { r.status = ParseStatus::BadRequest; return r; }
  for (unsigned char c : q.target)
    if (c < 0x21 || c == 0x7f) { r.status = ParseStatus::BadRequest; return r; }
  for (unsigned char c : q.method)
    if (!std::isupper(c)) { r.status = ParseStatus::BadRequest; return r; }

  size_t q_pos = q.target.find('?');
  q.path = q_pos == std::string::npos ? q.target : q.target.substr(0, q_pos);
  q.query = q_pos == std::string::npos ? "" : q.target.substr(q_pos + 1);

  // headers
  size_t pos = le == std::string::npos ? head.size() : le + 2;
  int count = 0;
  while (pos < head.size()) {
    size_t e = head.find("\r\n", pos);
    std::string h = head.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
    pos = e == std::string::npos ? head.size() : e + 2;
    if (++count > 64) { r.status = ParseStatus::TooLarge; return r; }
    size_t colon = h.find(':');
    if (colon == std::string::npos || colon == 0) { r.status = ParseStatus::BadRequest; return r; }
    q.headers[lower(h.substr(0, colon))] = trim(h.substr(colon + 1));
  }

  if (q.method != "GET" && q.method != "POST" && q.method != "HEAD") { r.status = ParseStatus::MethodNotAllowed; return r; }

  size_t body_len = 0;
  auto cl = q.headers.find("content-length");
  if (cl != q.headers.end()) {
    const std::string& v = cl->second;
    if (v.empty() || v.size() > (headers_only ? 12u : 9u) || v.find_first_not_of("0123456789") != std::string::npos) {
      r.status = ParseStatus::BadRequest; return r;
    }
    body_len = std::strtoull(v.c_str(), nullptr, 10);
    if (!headers_only && body_len > max_body) { r.status = ParseStatus::TooLarge; return r; }
  }
  q.content_length = body_len;
  if (headers_only) { r.consumed = he + 4; r.status = ParseStatus::Ok; return r; }
  size_t total = he + 4 + body_len;
  if (buf.size() < total) { r.status = ParseStatus::Incomplete; return r; }
  q.body = buf.substr(he + 4, body_len);
  r.consumed = total;
  r.status = ParseStatus::Ok;
  return r;
}

static bool name_ok(const std::string& s, size_t max_len) {
  if (s.empty() || s.size() > max_len) return false;
  for (unsigned char c : s)
    if (!(std::islower(c) || std::isdigit(c) || c == '_' || c == '-')) return false;
  return true;
}

bool parse_segment_path(const std::string& path, SegmentRef& out) {
  auto parts = split(path, '/');  // "", "hls", video, rendition, file
  if (parts.size() != 5 || !parts[0].empty() || parts[1] != "hls") return false;
  if (!name_ok(parts[2], 32)) return false;
  const std::string& rend = parts[3];
  if (rend.size() < 2 || rend.size() > 5 || rend.back() != 'p' ||
      rend.find_first_not_of("0123456789") != rend.size() - 1) return false;
  const std::string& f = parts[4];
  // seg_NNN.ts  (3 digits)
  if (f.size() != 10 || f.compare(0, 4, "seg_") != 0 || f.compare(7, 3, ".ts") != 0) return false;
  for (int i = 4; i < 7; ++i) if (!std::isdigit((unsigned char)f[i])) return false;
  out.video = parts[2];
  out.rendition = rend;
  out.seg = std::atoi(f.substr(4, 3).c_str());
  return true;
}

bool is_safe_static_path(const std::string& p) {
  if (p.empty() || p[0] != '/' || p.size() > 200) return false;
  if (p.find("..") != std::string::npos || p.find("//") != std::string::npos) return false;
  for (unsigned char c : p)
    if (!(std::isalnum(c) || c == '.' || c == '/' || c == '-' || c == '_')) return false;
  return true;
}

std::string mime_for(const std::string& path) {
  size_t d = path.rfind('.');
  std::string e = d == std::string::npos ? "" : lower(path.substr(d + 1));
  if (e == "html") return "text/html; charset=utf-8";
  if (e == "js") return "application/javascript; charset=utf-8";
  if (e == "css") return "text/css; charset=utf-8";
  if (e == "json") return "application/json";
  if (e == "m3u8") return "application/vnd.apple.mpegurl";
  if (e == "ts") return "video/mp2t";
  if (e == "jpg" || e == "jpeg") return "image/jpeg";
  if (e == "png") return "image/png";
  if (e == "svg") return "image/svg+xml";
  if (e == "map") return "application/json";
  return "application/octet-stream";
}

const char* status_text(int c) {
  switch (c) {
    case 200: return "OK";
    case 204: return "No Content";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Unknown";
  }
}

std::string build_header(int code, const std::string& ct, size_t len, bool ka, const std::string& extra) {
  std::string h = "HTTP/1.1 " + std::to_string(code) + " " + status_text(code) + "\r\n";
  h += "Content-Type: " + ct + "\r\n";
  h += "Content-Length: " + std::to_string(len) + "\r\n";
  h += std::string("Connection: ") + (ka ? "keep-alive" : "close") + "\r\n";
  h += "X-Content-Type-Options: nosniff\r\n";
  h += extra;
  h += "\r\n";
  return h;
}

std::string simple_response(int code, const std::string& ct, const std::string& body, bool ka,
                            const std::string& extra) {
  return build_header(code, ct, body.size(), ka, extra) + body;
}

}  // namespace http
