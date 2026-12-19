#pragma once

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "dlna.h"

namespace dlna_request {

constexpr size_t REQUEST_WIRE_MAX = 64 * 1024;

struct Request {
  char method[16];
  char path[96];
  char soapAction[100];
  char sid[42];
  char callback[120];
  char userAgent[40];
  size_t contentLength;
  bool hasLength;
  bool close;
  bool expectContinue;
};

inline void copyString(char *dst, size_t size, const char *src) {
  if (!dst || !size) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  const size_t len = strnlen(src, size - 1);
  memmove(dst, src, len);
  dst[len] = '\0';
}

inline const char *xmlEntity(char c, bool nested = false) {
  switch (c) {
    case '&': return nested ? "&amp;amp;" : "&amp;";
    case '<': return nested ? "&amp;lt;" : "&lt;";
    case '>': return nested ? "&amp;gt;" : "&gt;";
    case '"': return nested ? "&amp;quot;" : "&quot;";
    case '\'': return nested ? "&amp;apos;" : "&apos;";
    default: return nullptr;
  }
}

inline size_t escapedLength(const char *src, bool nested = false) {
  size_t len = 0;
  for (const char *p = src; *p; ++p) {
    const char *entity = xmlEntity(*p, nested);
    len += entity ? strlen(entity) : (unsigned char)*p >= 0x20;
  }
  return len;
}

inline void xmlEscape(char *dst, size_t size, const char *src) {
  if (!size) return;
  size_t len = 0;
  for (const char *p = src; *p; ++p) {
    const char *entity = xmlEntity(*p);
    const size_t count = entity ? strlen(entity) : (unsigned char)*p >= 0x20;
    if (len + count >= size) break;
    if (count) memcpy(dst + len, entity ? entity : p, count);
    len += count;
  }
  dst[len] = '\0';
}

// Extract a leaf by local name. An optional CDATA wrapper is used by some
// controllers. The result may overlap the input, including for long URIs.
inline bool xmlValue(const char *body, const char *tag, char *out, size_t size,
              bool allowTruncation = true, bool *cdata = nullptr) {
  if (!body || !tag || !out || !size) return false;
  const size_t tagLen = strlen(tag);
  for (const char *p = body; (p = strchr(p, '<')) != nullptr; p++) {
    const char *name = p + 1;
    if (*name == '/' || *name == '?' || *name == '!') continue;
    const size_t nameLen = strcspn(name, "> \t\r\n/");
    const char *colon = (const char *)memchr(name, ':', nameLen);
    const char *local = colon ? colon + 1 : name;
    if ((size_t)(name + nameLen - local) != tagLen ||
        memcmp(local, tag, tagLen) != 0) continue;
    const char *openEnd = strchr(name + nameLen, '>');
    if (!openEnd || openEnd[-1] == '/') return false;

    const char *value = openEnd + 1;
    const bool inCdata = strncmp(value, "<![CDATA[", 9) == 0;
    if (inCdata) value += 9;
    const char *end = inCdata ? strstr(value, "]]>") : strchr(value, '<');
    if (!end) return false;
    const char *closing = end + (inCdata ? 3 : 0);
    if (strncmp(closing, "</", 2) != 0 ||
        strncmp(closing + 2, name, nameLen) != 0 ||
        closing[nameLen + 2] != '>') return false;
    size_t len = (size_t)(end - value);
    if (len >= size) {
      if (!allowTruncation) return false;
      len = size - 1;
    }
    memmove(out, value, len);
    out[len] = '\0';
    if (cdata) *cdata = inCdata;
    return true;
  }
  return false;
}

/// Minimal XML entity decoding, in place. Controllers escape the URI they send.
inline void xmlUnescape(char *s) {
  char *w = s;
  for (char *r = s; *r;) {
    if (*r == '&') {
      if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 5; continue; }
      if (strncmp(r, "&lt;", 4) == 0) { *w++ = '<'; r += 4; continue; }
      if (strncmp(r, "&gt;", 4) == 0) { *w++ = '>'; r += 4; continue; }
      if (strncmp(r, "&quot;", 6) == 0) { *w++ = '"'; r += 6; continue; }
      if (strncmp(r, "&apos;", 6) == 0) { *w++ = '\''; r += 6; continue; }
      if (r[1] == '#') {
        const bool hex = r[2] == 'x';
        const char *digits = r + (hex ? 3 : 2);
        char *end = nullptr;
        const unsigned long cp = strtoul(digits, &end, hex ? 16 : 10);
        if (end > digits && end - digits <= 8 && *end == ';' &&
            cp >= 0x20 && cp < 0x7f) {
          *w++ = (char)cp;
          r = end + 1;
          continue;
        }
      }
    }
    *w++ = *r++;
  }
  *w = '\0';
}

inline bool uriAcceptable(const char *uri) {
  if (!uri || strncasecmp(uri, "http://", 7) != 0 ||
      strlen(uri) >= DLNA_URI_MAX) return false;
  const char *authority = uri + 7;
  const size_t hostLen = strcspn(authority, "/?#");
  if (!hostLen || memchr(authority, '@', hostLen)) return false;
  for (const char *p = authority; *p; p++) {
    if ((unsigned char)*p <= 0x20 || *p == 0x7f) return false;
  }
  return true;
}

inline bool processLine(Request &req, char *line) {
  if (!req.method[0]) {
    char *path = strchr(line, ' ');
    if (!path) return false;
    *path++ = '\0';
    char *version = strchr(path, ' ');
    if (!version || strncmp(version + 1, "HTTP/1.", 7) != 0) return false;
    *version++ = '\0';
    if (!line[0] || path[0] != '/' ||
        strlen(line) >= sizeof(req.method) || strlen(path) >= sizeof(req.path))
      return false;
    copyString(req.method, sizeof(req.method), line);
    copyString(req.path, sizeof(req.path), path);
    req.close = strcmp(version, "HTTP/1.0") == 0;
    return true;
  }
  char *value = strchr(line, ':');
  if (!value) return false;
  *value++ = '\0';
  while (*value == ' ' || *value == '\t') value++;
  if (strcasecmp(line, "CONTENT-LENGTH") == 0) {
    char *end;
    const unsigned long bytes = strtoul(value, &end, 10);
    if (end == value || bytes > REQUEST_WIRE_MAX || !isdigit((unsigned char)*value)) return false;
    while (*end == ' ' || *end == '\t') end++;
    if (*end || (req.hasLength && req.contentLength != bytes)) return false;
    req.contentLength = bytes;
    req.hasLength = true;
  } else if (strcasecmp(line, "TRANSFER-ENCODING") == 0) {
    return false;
  } else if (strcasecmp(line, "SOAPACTION") == 0) {
    if (strlen(value) >= sizeof(req.soapAction)) return false;
    copyString(req.soapAction, sizeof(req.soapAction), value);
  } else if (strcasecmp(line, "SID") == 0) {
    copyString(req.sid, sizeof(req.sid), value);
  } else if (strcasecmp(line, "CALLBACK") == 0) {
    const char *lt = strchr(value, '<');
    char *gt = lt ? strchr(value, '>') : nullptr;
    if (gt && (size_t)(gt - lt - 1) < sizeof(req.callback)) {
      *gt = '\0';
      copyString(req.callback, sizeof(req.callback), lt + 1);
    }
  } else if (strcasecmp(line, "USER-AGENT") == 0) {
    copyString(req.userAgent, sizeof(req.userAgent), value);
  } else if (strcasecmp(line, "CONNECTION") == 0) {
    if (strcasecmp(value, "close") == 0) req.close = true;
    else if (strcasecmp(value, "keep-alive") == 0) req.close = false;
  } else if (strcasecmp(line, "EXPECT") == 0) {
    if (strcasecmp(value, "100-continue") != 0) return false;
    req.expectContinue = true;
  }
  return true;
}

}  // namespace dlna_request
