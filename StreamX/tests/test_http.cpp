#include "http.hpp"
#include "minitest.hpp"
using namespace http;

TEST(parses_get_with_headers_and_cookies) {
  auto r = parse_request("GET /api/stats?x=1&y=2 HTTP/1.1\r\nHost: a\r\nCookie: plan=gold; cid=7\r\nX-Plan: Gold\r\n\r\n");
  CHECK(r.status == ParseStatus::Ok);
  CHECK_EQ(r.req.method, std::string("GET"));
  CHECK_EQ(r.req.path, std::string("/api/stats"));
  CHECK_EQ(r.req.query_param("y"), std::string("2"));
  CHECK_EQ(r.req.cookie("cid"), std::string("7"));
  CHECK_EQ(r.req.cookie("plan"), std::string("gold"));
  CHECK_EQ(r.req.header("x-plan"), std::string("Gold"));
  CHECK(r.req.keep_alive());
}
TEST(incomplete_until_blank_line) {
  CHECK(parse_request("GET / HTTP/1.1\r\nHost: a\r\n").status == ParseStatus::Incomplete);
}
TEST(post_waits_for_full_body) {
  std::string head = "POST /api/login HTTP/1.1\r\nContent-Length: 5\r\n\r\n";
  CHECK(parse_request(head + "ab").status == ParseStatus::Incomplete);
  auto r = parse_request(head + "abcde" + "GET /next");
  CHECK(r.status == ParseStatus::Ok);
  CHECK_EQ(r.req.body, std::string("abcde"));
  CHECK_EQ(r.consumed, head.size() + 5);   // pipelined bytes are left in the buffer
}
TEST(rejects_bad_input) {
  CHECK(parse_request("GARBAGE\r\n\r\n").status == ParseStatus::BadRequest);
  CHECK(parse_request("GET / HTTP/9.9\r\n\r\n").status == ParseStatus::BadRequest);
  CHECK(parse_request("GET noslash HTTP/1.1\r\n\r\n").status == ParseStatus::BadRequest);
  CHECK(parse_request("GET / HTTP/1.1\r\nbadheader\r\n\r\n").status == ParseStatus::BadRequest);
  CHECK(parse_request("POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n").status == ParseStatus::BadRequest);
  CHECK(parse_request(std::string("GET /\x01x HTTP/1.1\r\n\r\n")).status == ParseStatus::BadRequest);
  CHECK(parse_request("get / HTTP/1.1\r\n\r\n").status == ParseStatus::BadRequest);
}
TEST(rejects_wrong_method_and_big_requests) {
  CHECK(parse_request("DELETE / HTTP/1.1\r\n\r\n").status == ParseStatus::MethodNotAllowed);
  CHECK(parse_request("PUT / HTTP/1.1\r\n\r\n").status == ParseStatus::MethodNotAllowed);
  CHECK(parse_request(std::string(9000, 'a')).status == ParseStatus::TooLarge);
  CHECK(parse_request("POST / HTTP/1.1\r\nContent-Length: 999999\r\n\r\n").status == ParseStatus::TooLarge);
}
TEST(keep_alive_rules) {
  CHECK(!parse_request("GET / HTTP/1.1\r\nConnection: close\r\n\r\n").req.keep_alive());
  CHECK(!parse_request("GET / HTTP/1.0\r\n\r\n").req.keep_alive());
  CHECK(parse_request("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n").req.keep_alive());
}
TEST(segment_path_whitelist) {
  SegmentRef s;
  CHECK(parse_segment_path("/hls/demo1/720p/seg_012.ts", s));
  CHECK_EQ(s.video, std::string("demo1")); CHECK_EQ(s.rendition, std::string("720p")); CHECK_EQ(s.seg, 12);
  CHECK(!parse_segment_path("/hls/../etc/720p/seg_012.ts", s));
  CHECK(!parse_segment_path("/hls/demo1/720p/seg_12.ts", s));
  CHECK(!parse_segment_path("/hls/demo1/720p/../seg_012.ts", s));
  CHECK(!parse_segment_path("/hls/DEMO/720p/seg_012.ts", s));
  CHECK(!parse_segment_path("/hls/demo1/abc/seg_012.ts", s));
  CHECK(!parse_segment_path("/hls/demo1/720p/seg_012.mp4", s));
  CHECK(!parse_segment_path("/hls/demo1/720p/index.m3u8", s));
}
TEST(static_path_safety) {
  CHECK(is_safe_static_path("/css/theme.css"));
  CHECK(is_safe_static_path("/hls/demo1/master.m3u8"));
  CHECK(!is_safe_static_path("/../secret"));
  CHECK(!is_safe_static_path("/a//b"));
  CHECK(!is_safe_static_path("/a b"));
  CHECK(!is_safe_static_path("/a\\b"));
  CHECK(!is_safe_static_path("relative"));
  CHECK(!is_safe_static_path("/%2e%2e/x"));
}
TEST(mime_and_response) {
  CHECK_EQ(mime_for("/x/index.m3u8"), std::string("application/vnd.apple.mpegurl"));
  CHECK_EQ(mime_for("/x/seg_001.ts"), std::string("video/mp2t"));
  std::string r = simple_response(404, "text/plain", "no", true);
  CHECK(r.find("HTTP/1.1 404 Not Found\r\n") == 0);
  CHECK(r.find("Content-Length: 2\r\n") != std::string::npos);
  CHECK(r.size() > 2 && r.substr(r.size() - 2) == "no");
}
TEST(headers_only_mode_for_big_uploads) {
  std::string raw = "POST /api/videos/upload HTTP/1.1\r\nContent-Length: 3000000000\r\nX-Title: A\r\n\r\nBODY";
  CHECK(parse_request(raw).status == ParseStatus::TooLarge || parse_request(raw).status == ParseStatus::BadRequest);   // normal mode refuses 3 GB
  auto r = parse_request(raw, 8192, 0, true);
  CHECK(r.status == ParseStatus::Ok);
  CHECK_EQ(r.req.content_length, (size_t)3000000000ULL);
  CHECK_EQ(r.consumed, raw.size() - 4);                  // stops right after the headers; "BODY" is left for the caller
  CHECK_EQ(r.req.header("x-title"), std::string("A"));
}
MINITEST_MAIN
