// Minimal HTTP/1.1 request parser and response helpers (E2 - Computer Networks).
// The parser is a pure function: string in, Request or error out. No sockets, easy to unit-test.
#pragma once
#include <cctype>
#include <map>
#include <string>

namespace http {

struct Request {
  std::string method, target, path, query, version;
  std::map<std::string, std::string> headers;  // lower-case names
  std::string body;
  size_t content_length = 0;   // set by parse_request (also in headers_only mode)
  std::string header(const std::string& k) const;
  std::string cookie(const std::string& k) const;
  std::string query_param(const std::string& k) const;
  bool keep_alive() const;
};

enum class ParseStatus { Ok, Incomplete, BadRequest, TooLarge, MethodNotAllowed };

struct ParseResult {
  ParseStatus status = ParseStatus::Incomplete;
  Request req;
  size_t consumed = 0;  // bytes of `buf` used by this request (when Ok)
};

// headers_only: stop after the header block and do NOT read the body (used for big uploads that are streamed to disk).
ParseResult parse_request(const std::string& buf, size_t max_header = 8192, size_t max_body = 65536, bool headers_only = false);

// /hls/<video>/<rendition>/seg_NNN.ts  (whitelist; anything else is rejected)
struct SegmentRef { std::string video, rendition; int seg = 0; };
bool parse_segment_path(const std::string& path, SegmentRef& out);

// Only [A-Za-z0-9._/-], no "..", no "//". Prevents path traversal for static files.
bool is_safe_static_path(const std::string& path);

std::string mime_for(const std::string& path);
const char* status_text(int code);

// Header block only (used for chunks, where the body is sent separately in throttled slices).
std::string build_header(int code, const std::string& content_type, size_t content_length,
                         bool keep_alive, const std::string& extra_headers = "");
std::string simple_response(int code, const std::string& content_type, const std::string& body,
                            bool keep_alive, const std::string& extra_headers = "");

}  // namespace http
