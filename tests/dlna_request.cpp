#include "dlna_request.h"
#include "http_chunk.h"

#include <cassert>
#include <string>

using namespace dlna_request;

static bool line(Request &request, std::string value) {
  return processLine(request, value.data());
}

static void testChunkFraming() {
  HttpChunk chunk;
  for (char ch : std::string("F;ext=value\r")) chunk.delimiter(ch);
  assert(chunk.needsFraming() && chunk.remaining() == 0);
  chunk.delimiter('\n');
  assert(chunk.remaining() == 15 && !chunk.needsFraming());
  chunk.consume(12);
  assert(chunk.remaining() == 3);
  chunk.consume(3);
  for (char ch : std::string("\r\n1\r\n")) chunk.delimiter(ch);
  assert(chunk.remaining() == 1);
  chunk.consume(1);
  for (char ch : std::string("\r\n0\r\n")) chunk.delimiter(ch);
  assert(chunk.finished() && !chunk.failed());

  HttpChunk oversized;
  for (char ch : std::string("100000000\r\n")) oversized.delimiter(ch);
  assert(oversized.failed());

  HttpChunk malformed;
  for (char ch : std::string("1\r\n")) malformed.delimiter(ch);
  malformed.consume(1);
  malformed.delimiter('X');
  assert(malformed.failed());
}

int main() {
  testChunkFraming();
  Request req{};
  assert(line(req, "POST /ctrl/avt HTTP/1.1"));
  assert(strcmp(req.method, "POST") == 0 && strcmp(req.path, "/ctrl/avt") == 0);
  assert(line(req, "Content-Length: 4096"));
  assert(line(req, "Content-Length:\t4096 "));
  assert(req.contentLength == 4096 && req.hasLength);
  assert(!line(req, "Content-Length: 4097"));
  assert(!line(req, "Content-Length: -1"));
  assert(!line(req, "Content-Length: 12xyz"));
  assert(!line(req, "Content-Length: 65537"));
  assert(!line(req, "Content-Length: 999999999999999999999999999999"));
  assert(!line(req, "Transfer-Encoding: chunked"));
  assert(line(req, "Expect: 100-continue") && req.expectContinue);
  assert(line(req, "Connection: close") && req.close);

  Request older{};
  assert(line(older, "HEAD /desc.xml HTTP/1.0") && older.close);
  assert(line(older, "Connection: keep-alive") && !older.close);
  assert(!line(req, "CALLBACK"));
  assert(line(req, "CALLBACK: <http://192.0.2.1:5000/event>"));
  assert(strcmp(req.callback, "http://192.0.2.1:5000/event") == 0);

  std::string uri = "http://192.0.2.1:12345/track.mp3?";
  std::string encoded = uri;
  while (uri.size() + 4 < DLNA_URI_MAX) {
    uri += "k=1&";
    encoded += "k=1&amp;";
  }
  assert(encoded.size() >= DLNA_URI_MAX);
  std::string soap = "<u:SetAVTransportURI><n:CurrentURI>" + encoded +
      "</n:CurrentURI><CurrentURIMetaData/></u:SetAVTransportURI>";
  bool cdata = true;
  assert(xmlValue(soap.c_str(), "CurrentURI", soap.data(), soap.size() + 1,
                  false, &cdata));
  assert(!cdata);
  xmlUnescape(soap.data());
  assert(strcmp(soap.c_str(), uri.c_str()) == 0 && uriAcceptable(soap.c_str()));

  char value[128];
  assert(xmlValue("<CurrentURI><![CDATA[http://server/a?a=1&b=2]]></CurrentURI>",
                  "CurrentURI", value, sizeof(value), false, &cdata) && cdata);
  assert(strcmp(value, "http://server/a?a=1&b=2") == 0);
  assert(!xmlValue("<CurrentURI>http://server/a</Different>", "CurrentURI",
                   value, sizeof(value), false));
  assert(!xmlValue("<CurrentURI>http://server/a</CurrentURI>", "CurrentURI",
                   value, 12, false));
  assert(!xmlValue("<CurrentURI>http://server/a", "CurrentURI", value, sizeof(value)));
  assert(!xmlValue("<CurrentURIMetaData>sample</CurrentURIMetaData>", "CurrentURI",
                   value, sizeof(value)));
  char numeric[] = "http://server/a?a=1&#x26;b=2&#38;c=3";
  xmlUnescape(numeric);
  assert(strcmp(numeric, "http://server/a?a=1&b=2&c=3") == 0);
  assert(!uriAcceptable("http://user:password@host/track"));
  assert(!uriAcceptable("http:///track"));
  assert(!uriAcceptable("http://host/track\r\nContent-Type: audio/mpeg"));
  assert(!uriAcceptable(std::string(DLNA_URI_MAX, 'a').insert(0, "http://").c_str()));
  char escaped[64];
  xmlEscape(escaped, sizeof(escaped), "<a&b>");
  assert(strcmp(escaped, "&lt;a&amp;b&gt;") == 0);
  assert(escapedLength("<a&b>") == strlen(escaped));
  assert(escapedLength("&", true) == strlen("&amp;amp;"));
  puts("DLNA: SOAP URLs, request headers, XML escaping and split HTTP chunks passed");
}
