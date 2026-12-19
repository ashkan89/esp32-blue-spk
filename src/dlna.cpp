// SSDP discovery, UPnP AV control and eventing for the shared network player.

#include "dlna.h"
#include "heap_guard.h"

#if CAP_DLNA

#include <Arduino.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <errno.h>
#include <lwip/sockets.h>

#include <string.h>
#include <ctype.h>

#include "app_config.h"
#include "management.h"
#include "net_radio.h"
#include "dlna_request.h"

/*
 * The renderer accepts exactly what the player accepts.
 *
 * These were equal by coincidence once, and a URI that passed
 * uriAcceptable() and was then refused by net_radio_play_url() would fail as
 * a bare "transport not available" with nothing to explain it. Checked here
 * so the two cannot drift.
 */
static_assert(DLNA_URI_MAX <= RADIO_PLAY_URL_MAX,
              "a URI the renderer accepts must fit the player's buffer");

namespace {

using namespace dlna_request;

// ============================================================== constants ===

const char *SSDP_MULTICAST = "239.255.255.250";
const uint16_t SSDP_PORT = 1900;

/// How long a controller may cache our announcement, in seconds, and therefore
/// how often we re-announce (at half of it, which is what the specification
/// asks for and what stops a renderer vanishing from a controller's list).
const uint32_t SSDP_MAX_AGE = 1800;
const uint32_t SSDP_ALIVE_MS = (SSDP_MAX_AGE / 2) * 1000UL;

/// A controller's M-SEARCH carries an MX -- the most seconds it will wait for
/// answers, so that a hundred devices do not reply at once. We wait a small
/// random fraction of it. Capped low because there are not a hundred devices
/// here and a slow answer looks like no answer.
const uint32_t SSDP_MX_CAP_MS = 800;

// Keep only the start of large SOAP bodies, but consume their entire framing.
constexpr size_t REQUEST_BODY_MAX = BOARD_EXPECTS_PSRAM ? 4096 : 2048;
constexpr size_t REQUEST_LINE_MAX = 512;
constexpr uint32_t REQUEST_TIMEOUT_MS = 1500;

/// GENA subscription lifetime, in seconds, and what we grant regardless of what
/// was asked for. Long enough that a controller is not renewing constantly,
/// short enough that one that walked away is forgotten.
const uint32_t SUBSCRIPTION_SECS = 300;

/// The renderer's own volume scale. UPnP RenderingControl is 0..100; everything
/// inside this firmware is 0..127.
const uint8_t UPNP_VOLUME_MAX = 100;

// =============================================================== identity ===

char uuid[40];
char friendlyName[64];
char location[64];
char serverHeader[80];

bool enabled;
bool running;
uint16_t port = DLNA_PORT;

int http = -1;
int ssdp = -1;
IPAddress advertisedIp;
uint32_t nextAlive;
uint32_t nextStartAttempt;

constexpr size_t RESPONSE_BYTES = 2304;
constexpr size_t SSDP_BYTES = 512;

class Buffer {
 public:
  explicit Buffer(size_t len) : data((char *)board_alloc(len, true)) {}
  ~Buffer() { board_free(data); }
  Buffer(const Buffer &) = delete;
  Buffer &operator=(const Buffer &) = delete;
  char *const data;
};

struct PendingReply {
  const char *st;
  sockaddr_in to;
  uint32_t dueAt;
};
PendingReply pending[8];

constexpr uint32_t IDLE_MS = 4000;
constexpr size_t PARKED_MAX = BOARD_EXPECTS_PSRAM ? 6 : 4;

// lwIP owns the receive queue. A socket here needs no second Arduino
// receive buffer or heap allocation for a shared client handle.
class ControlSocket {
 public:
  int fd() const { return socketFd; }
  void set(int fd) { socketFd = fd; }
  void stop() {
    if (socketFd >= 0) close(socketFd);
    socketFd = -1;
  }

 private:
  int socketFd = -1;
};

struct Parked {
  ControlSocket client;
  uint32_t deadline;
};
Parked parked[PARKED_MAX];
size_t nextClient;

// Only one request is assembled at a time. Idle sockets have no body or
// ControlSocket receive buffer. Raw reads leave subsequent requests queued.
struct HttpInput {
  Parked *slot;
  Request req;
  char line[REQUEST_LINE_MAX];
  char *body;
  size_t lineUsed;
  size_t headersRead;
  size_t bodyRead;
  size_t bodyKeep;
  bool headersDone;
};
HttpInput input;

bool headOnly;
bool closeResponse;
uint32_t writeDeadline;

// =========================================================== renderer state ==

/*
 * What the controller last asked for.
 *
 * Held separately from the radio's own status because a controller asks
 * questions the radio has no answer to -- "what URI did I give you", "what did
 * its metadata say it was called" -- and because the answer to those must not
 * change when a stream reconnects underneath.
 */
char currentUri[DLNA_URI_MAX];
char currentTitle[DLNA_TITLE_MAX];
char controllerName[40];
bool muted;
uint8_t volumeBeforeMute = 100;

DlnaTransport lastTransport = DLNA_STOPPED;
uint8_t lastVolume = 0xFF;
uint32_t soapRequests;
uint32_t lastActionAt;

const char SINK_PROTOCOL_INFO[] PROGMEM =
    "http-get:*:audio/mpeg:*,"
    "http-get:*:audio/mp3:*,"
    "http-get:*:audio/x-mpeg:*,"
    "http-get:*:audio/mpeg3:*,"
    "http-get:*:audio/aac:*,"
    "http-get:*:audio/aacp:*,"
    "http-get:*:audio/x-aac:*,"
    "http-get:*:audio/vnd.dlna.adts:*";

enum EventService : uint8_t { EVENT_TRANSPORT, EVENT_RENDERING, EVENT_CONNECTION };

struct Subscription {
  bool used;
  EventService service;
  char sid[42];      ///< "uuid:" + 36 + NUL
  char callback[120];
  uint32_t expiresAt;
  uint32_t seq;
  bool notifyPending;
};
Subscription subs[DLNA_MAX_SUBSCRIPTIONS];

// ================================================================ helpers ===

uint8_t toUpnpVolume(uint8_t v127) {
  return (uint8_t)(((uint16_t)v127 * UPNP_VOLUME_MAX + 63) / 127);
}
uint8_t fromUpnpVolume(uint8_t v100) {
  if (v100 > UPNP_VOLUME_MAX) v100 = UPNP_VOLUME_MAX;
  return (uint8_t)(((uint16_t)v100 * 127 + UPNP_VOLUME_MAX / 2) / UPNP_VOLUME_MAX);
}

/// "H:MM:SS", UPnP's duration format.
void formatDuration(char *out, size_t size, uint32_t seconds) {
  snprintf(out, size, "%u:%02u:%02u", (unsigned)(seconds / 3600),
           (unsigned)((seconds / 60) % 60), (unsigned)(seconds % 60));
}

bool wouldBlock() {
  return errno == EWOULDBLOCK || errno == EAGAIN;
}

void resetRequest() {
  board_free(input.body);
  input.body = nullptr;
  input.slot = nullptr;
}

void dropParked() {
  resetRequest();
  for (auto &p : parked) p.client.stop();
}

// Keep the bound for the whole response, including large SCPDs in flash.
bool writeResponse(ControlSocket &client, const char *data, size_t len) {
  while (len && client.fd() >= 0) {
    const int sent = send(client.fd(), data, len, MSG_DONTWAIT);
    if (sent > 0) {
      data += sent;
      len -= sent;
    } else if (sent < 0 && wouldBlock() &&
               (int32_t)(millis() - writeDeadline) < 0) {
      delay(1);
    } else {
      client.stop();
      return false;
    }
  }
  return len == 0;
}

bool writeResponse(ControlSocket &client, const char *data) {
  return writeResponse(client, data, strlen(data));
}

bool writeEscaped(ControlSocket &client, const char *data, bool nested = false) {
  char block[192];
  size_t used = 0;
  for (const char *p = data; *p; ++p) {
    const char *entity = xmlEntity(*p, nested);
    const size_t len = entity ? strlen(entity) : (unsigned char)*p >= 0x20;
    if (used + len > sizeof(block)) {
      if (!writeResponse(client, block, used)) return false;
      used = 0;
    }
    if (len) memcpy(block + used, entity ? entity : p, len);
    used += len;
  }
  return !used || writeResponse(client, block, used);
}

// ============================================================== identity ====

void buildIdentity() {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  /*
   * A UUID that survives a reboot, derived from the MAC.
   *
   * It must be stable: a controller remembers the renderer by its UDN, and a
   * device whose identity changes at every boot appears as a growing list of
   * dead entries. Version 4 shape, but the bytes are the MAC rather than random
   * -- which is what every embedded renderer does and what makes it repeatable.
   */
  snprintf(uuid, sizeof(uuid),
           "uuid:4d696e69-0000-4000-8000-%02x%02x%02x%02x%02x%02x", mac[0],
           mac[1], mac[2], mac[3], mac[4], mac[5]);

  const char *name = management_device_name(APP_NAME);
  copyString(friendlyName, sizeof(friendlyName), name && *name ? name : APP_NAME);

  snprintf(location, sizeof(location), "http://%s:%u/desc.xml",
           WiFi.localIP().toString().c_str(), (unsigned)port);
  snprintf(serverHeader, sizeof(serverHeader),
           "FreeRTOS/1.0 UPnP/1.0 %s/%s", APP_NAME, FW_VERSION);
}

// ============================================================ transport =====

DlnaTransport currentTransport() {
  if (!net_radio_running()) return DLNA_STOPPED;
  switch (net_radio_cast_state(currentUri)) {
    case RADIO_PLAYING: return DLNA_PLAYING;
    case RADIO_CONNECTING:
    case RADIO_BUFFERING:
    case RADIO_RECONNECTING: return DLNA_TRANSITIONING;
    default: return DLNA_STOPPED;
  }
}

const char *transportName(DlnaTransport t) {
  switch (t) {
    case DLNA_PLAYING: return "PLAYING";
    case DLNA_PAUSED: return "PAUSED_PLAYBACK";
    case DLNA_TRANSITIONING: return "TRANSITIONING";
    default: return "STOPPED";
  }
}

/*
 * Start playing what the controller handed us.
 *
 * The DFPlayer is stopped first, and that is the one-active-source rule rather
 * than politeness: in the Wi-Fi + DFPlayer profile both sources reach the jack
 * through a passive summing network, so two at once is audible as two at once.
 * Whoever asked most recently wins, which is the same rule the dashboard and
 * the console already follow.
 */
bool startPlayback() {
  heap_guard_mark("dlna: starting playback");
  if (!uriAcceptable(currentUri)) return false;
  if (!net_radio_running()) return false;
  if (currentTransport() != DLNA_STOPPED) return true;
  return net_radio_play_url(currentUri, currentTitle[0] ? currentTitle : nullptr,
                            /*cast=*/true);
}

// ================================================================ eventing ==

void markChanged();
void dropNotify();
extern Subscription *notifying;

/// Frees any subscription that has not been renewed. A controller that walks
/// out of range never unsubscribes, and without this the table fills with
/// callbacks nobody is listening to.
void expireSubscriptions() {
  const uint32_t now = millis();
  for (auto &s : subs) {
    if (s.used && (int32_t)(now - s.expiresAt) >= 0) {
      LOGF("[dlna] subscription %s expired\n", s.sid);
      if (notifying == &s) dropNotify();
      s.used = false;
    }
  }
}

uint8_t subscriptionCount() {
  uint8_t n = 0;
  for (auto &s : subs)
    if (s.used) n++;
  return n;
}

// One outbound socket at a time. EINPROGRESS is polled from loop(), so a
// sleeping controller cannot hold up a new Play or a DFPlayer command.
ControlSocket notifyClient;
int notifyFd = -1;
uint32_t notifyDeadline;
Subscription *notifying;

void dropNotify() {
  if (notifyFd >= 0) close(notifyFd);
  notifyFd = -1;
  notifying = nullptr;
}

bool callbackAddress(const char *callback, sockaddr_in &target) {
  if (strncasecmp(callback, "http://", 7) != 0) return false;
  const char *host = callback + 7;
  const char *path = strchr(host, '/');
  const char *end = path ? path : host + strlen(host);
  const char *colon = (const char *)memchr(host, ':', end - host);
  char address[16];
  const size_t size = (colon ? colon : end) - host;
  if (!size || size >= sizeof(address)) return false;
  memcpy(address, host, size);
  address[size] = '\0';
  char *portEnd = nullptr;
  const long cbPort = colon ? strtol(colon + 1, &portEnd, 10) : 80;
  if (cbPort < 1 || cbPort > 65535 || (colon && portEnd != end)) return false;
  target = {};
  target.sin_family = AF_INET;
  target.sin_port = htons((uint16_t)cbPort);
  if (inet_pton(AF_INET, address, &target.sin_addr) != 1) return false;
  return true;
}

void sendNotify(Subscription &s) {
  if (notifyFd < 0) {
    s.notifyPending = false;
    sockaddr_in target;
    if (!callbackAddress(s.callback, target)) return;
    notifyFd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (notifyFd < 0) return;
    if (fcntl(notifyFd, F_SETFL, O_NONBLOCK) < 0) {
      dropNotify();
      return;
    }
    notifying = &s;
    notifyDeadline = millis() + 500;
    if (connect(notifyFd, (sockaddr *)&target, sizeof(target)) < 0 &&
        errno != EINPROGRESS) {
      dropNotify();
    }
    return;
  }

  if (!s.used || (int32_t)(millis() - notifyDeadline) >= 0) {
    dropNotify();
    return;
  }
  fd_set writable;
  FD_ZERO(&writable);
  FD_SET(notifyFd, &writable);
  timeval timeout{};
  if (select(notifyFd + 1, nullptr, &writable, nullptr, &timeout) <= 0) return;
  int error = 0;
  socklen_t errorSize = sizeof(error);
  if (getsockopt(notifyFd, SOL_SOCKET, SO_ERROR, &error, &errorSize) < 0 ||
      error) {
    dropNotify();
    return;
  }

  const char *host = s.callback + 7;
  const char *path = strchr(host, '/');
  const size_t hostLen = path ? (size_t)(path - host) : strlen(host);
  char event[sizeof(SINK_PROTOCOL_INFO) + 260];
  const char *uri = "";
  constexpr char prefix[] =
      "<?xml version=\"1.0\"?><e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">";
  const char *beforeUri = "";
  const char *betweenUris = "";
  const char *afterUri = "";
  int eventLen = -1;
  switch (s.service) {
    case EVENT_TRANSPORT:
      uri = currentUri;
      eventLen = snprintf(event, sizeof(event),
          "<e:property><LastChange>"
          "&lt;Event xmlns=&quot;urn:schemas-upnp-org:metadata-1-0/AVT/&quot;&gt;"
          "&lt;InstanceID val=&quot;0&quot;&gt;"
          "&lt;TransportState val=&quot;%s&quot;/&gt;"
          "&lt;CurrentTrack val=&quot;%d&quot;/&gt;"
          "&lt;NumberOfTracks val=&quot;%d&quot;/&gt;",
          transportName(currentTransport()), currentUri[0] ? 1 : 0,
          currentUri[0] ? 1 : 0);
      beforeUri = "&lt;CurrentTrackURI val=&quot;";
      betweenUris = "&quot;/&gt;&lt;AVTransportURI val=&quot;";
      afterUri = "&quot;/&gt;&lt;/InstanceID&gt;&lt;/Event&gt;</LastChange></e:property>";
      break;
    case EVENT_RENDERING:
      eventLen = snprintf(event, sizeof(event),
          "<e:property><LastChange>"
          "&lt;Event xmlns=&quot;urn:schemas-upnp-org:metadata-1-0/RCS/&quot;&gt;"
          "&lt;InstanceID val=&quot;0&quot;&gt;"
          "&lt;Volume channel=&quot;Master&quot; val=&quot;%u&quot;/&gt;"
          "&lt;Mute channel=&quot;Master&quot; val=&quot;%d&quot;/&gt;"
          "&lt;/InstanceID&gt;&lt;/Event&gt;</LastChange></e:property>",
          (unsigned)toUpnpVolume(net_radio_volume()), muted ? 1 : 0);
      break;
    case EVENT_CONNECTION:
      eventLen = snprintf(event, sizeof(event),
          "<e:property><SourceProtocolInfo/></e:property>"
          "<e:property><SinkProtocolInfo>%s</SinkProtocolInfo></e:property>"
          "<e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property>",
          SINK_PROTOCOL_INFO);
      break;
  }
  if (eventLen < 0 || (size_t)eventLen >= sizeof(event)) {
    dropNotify();
    return;
  }
  constexpr char suffix[] = "</e:propertyset>";
  const size_t contentLen = sizeof(prefix) + sizeof(suffix) - 2 + eventLen +
      strlen(beforeUri) + strlen(betweenUris) + strlen(afterUri) +
      2 * escapedLength(uri, true);
  char header[416];
  const int len = snprintf(header, sizeof(header),
      "NOTIFY %s HTTP/1.1\r\nHOST: %.*s\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
      "NT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %s\r\nSEQ: %u\r\n"
      "CONTENT-LENGTH: %u\r\nConnection: close\r\n\r\n",
      path ? path : "/", (int)hostLen, host, s.sid, (unsigned)s.seq,
      (unsigned)contentLen);
  if (len <= 0 || (size_t)len >= sizeof(header)) {
    dropNotify();
    return;
  }
  notifyClient.set(notifyFd);
  notifyFd = -1;
  notifying = nullptr;
  writeDeadline = millis() + 40;
  if (writeResponse(notifyClient, header, len) && writeResponse(notifyClient, prefix) &&
      writeResponse(notifyClient, event, eventLen) && writeResponse(notifyClient, beforeUri) &&
      writeEscaped(notifyClient, uri, true) && writeResponse(notifyClient, betweenUris) &&
      writeEscaped(notifyClient, uri, true) && writeResponse(notifyClient, afterUri) &&
      writeResponse(notifyClient, suffix)) {
    s.seq = s.seq == UINT32_MAX ? 1 : s.seq + 1;
    notifyDeadline = millis() + 500;
  } else {
    notifyClient.stop();
  }
}

/// Something a subscriber cares about changed. Flags them; loop() does the
/// sending, one at a time.
void markChanged() {
  for (auto &s : subs)
    if (s.used && s.service != EVENT_CONNECTION) s.notifyPending = true;
}

// ============================================================ HTTP plumbing ==

bool sendHeaders(ControlSocket &client, int code, const char *contentType,
                 size_t len, const char *extra = nullptr) {
  char header[480];
  const int size = snprintf(header, sizeof(header),
      "HTTP/1.1 %d %s\r\n%s%s%sCONTENT-LENGTH: %u\r\nSERVER: %s\r\n"
      "EXT:\r\nConnection: %s\r\n%s\r\n",
      code, code == 200 ? "OK" : code == 404 ? "Not Found" : "Error",
      contentType ? "CONTENT-TYPE: " : "", contentType ? contentType : "",
      contentType ? "\r\n" : "", (unsigned)len, serverHeader,
      closeResponse ? "close" : "keep-alive", extra ? extra : "");
  return size > 0 && (size_t)size < sizeof(header) &&
         writeResponse(client, header, size);
}

void sendResponse(ControlSocket &client, int code, const char *contentType,
                  const char *body, const char *extra = nullptr) {
  const size_t len = body ? strlen(body) : 0;
  if (sendHeaders(client, code, contentType, len, extra) && len && !headOnly)
    writeResponse(client, body, len);
}

/// A SOAP fault, in the shape a controller expects. `code` is a UPnP error
/// number: 402 invalid args, 701 transition not available, 714 unsupported
/// media, 501 action failed.
void sendSoapFault(ControlSocket &client, int code, const char *reason) {
  Buffer response(RESPONSE_BYTES);
  char *body = response.data;
  if (!body) { sendResponse(client, 503, nullptr, nullptr); return; }
  snprintf(body, RESPONSE_BYTES,
           "<?xml version=\"1.0\"?>"
           "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
           "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
           "<s:Body><s:Fault><faultcode>s:Client</faultcode>"
           "<faultstring>UPnPError</faultstring><detail>"
           "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">"
           "<errorCode>%d</errorCode><errorDescription>%s</errorDescription>"
           "</UPnPError></detail></s:Fault></s:Body></s:Envelope>",
           code, reason);
  sendResponse(client, 500, "text/xml; charset=\"utf-8\"", body);
}

void sendSoapOk(ControlSocket &client, const char *service, const char *action,
                const char *args, const char *uri = "", const char *after = "") {
  char start[340];
  char end[100];
  const int startLen = snprintf(start, sizeof(start),
      "<?xml version=\"1.0\"?>"
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
      "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
      "<s:Body><u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">",
      action, service);
  const int endLen = snprintf(end, sizeof(end),
      "</u:%sResponse></s:Body></s:Envelope>", action);
  const size_t total = startLen + endLen + strlen(args) + escapedLength(uri) + strlen(after);
  if (sendHeaders(client, 200, "text/xml; charset=\"utf-8\"", total)) {
    writeResponse(client, start, startLen);
    writeResponse(client, args);
    writeEscaped(client, uri);
    writeResponse(client, after);
    writeResponse(client, end, endLen);
  }
}

// ================================================================== XML ======

void serveDeviceDescription(ControlSocket &client) {
  char name[sizeof(friendlyName) * 6 + 1];
  xmlEscape(name, sizeof(name), friendlyName);
  Buffer response(RESPONSE_BYTES);
  char *body = response.data;
  if (!body) { sendResponse(client, 503, nullptr, nullptr); return; }
  snprintf(
      body, RESPONSE_BYTES,
      "<?xml version=\"1.0\"?>"
      "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" "
      "xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">"
      "<specVersion><major>1</major><minor>0</minor></specVersion>"
      "<device>"
      "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
      "<dlna:X_DLNADOC xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">DMR-1.50"
      "</dlna:X_DLNADOC>"
      "<friendlyName>%s</friendlyName>"
      "<manufacturer>%s</manufacturer>"
      "<modelName>%s</modelName>"
      "<modelNumber>%s</modelNumber>"
      "<UDN>%s</UDN>"
      "<serviceList>"
      "<service>"
      "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
      "<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
      "<SCPDURL>/scpd/avt.xml</SCPDURL>"
      "<controlURL>/ctrl/avt</controlURL>"
      "<eventSubURL>/evt/avt</eventSubURL>"
      "</service>"
      "<service>"
      "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
      "<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
      "<SCPDURL>/scpd/rc.xml</SCPDURL>"
      "<controlURL>/ctrl/rc</controlURL>"
      "<eventSubURL>/evt/rc</eventSubURL>"
      "</service>"
      "<service>"
      "<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>"
      "<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
      "<SCPDURL>/scpd/cm.xml</SCPDURL>"
      "<controlURL>/ctrl/cm</controlURL>"
      "<eventSubURL>/evt/cm</eventSubURL>"
      "</service>"
      "</serviceList>"
      "</device></root>",
      name, "esp32-blue-spk", APP_NAME, FW_VERSION, uuid);
  sendResponse(client, 200, "text/xml; charset=\"utf-8\"", body);
}

/*
 * The service descriptions.
 *
 * Only the actions this renderer actually implements are listed. A controller
 * reads these to decide what to offer, so padding them out with actions that
 * would return "not implemented" is how a Seek button appears on a live stream.
 * The state variables are the minimum each service's specification requires
 * plus the ones the listed actions reference.
 */
const char SCPD_HEAD[] PROGMEM =
    "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>";
const char SCPD_TAIL[] PROGMEM = "</serviceStateTable></scpd>";

void serveScpd(ControlSocket &client, const char *actions,
               const char *variables) {
  // Streamed in three pieces rather than assembled: the AVTransport document is
  // larger than any buffer this file should be holding on the stack.
  const size_t total = strlen_P(SCPD_HEAD) + strlen(actions) +
                       strlen("</actionList><serviceStateTable>") +
                       strlen(variables) + strlen_P(SCPD_TAIL);
  if (sendHeaders(client, 200, "text/xml; charset=\"utf-8\"", total) &&
      !headOnly) {
    writeResponse(client, SCPD_HEAD);
    writeResponse(client, actions);
    writeResponse(client, "</actionList><serviceStateTable>");
    writeResponse(client, variables);
    writeResponse(client, SCPD_TAIL);
  }
}

#define ACT(name, args) "<action><name>" name "</name>" args "</action>"
#define ARG(name, dir, rel)                                              \
  "<argument><name>" name "</name><direction>" dir "</direction>"        \
  "<relatedStateVariable>" rel "</relatedStateVariable></argument>"
#define ARGS(x) "<argumentList>" x "</argumentList>"
#define VAR(name, type)                                                   \
  "<stateVariable sendEvents=\"no\"><name>" name "</name><dataType>" type \
  "</dataType></stateVariable>"
#define EVAR(name, type)                                                   \
  "<stateVariable sendEvents=\"yes\"><name>" name "</name><dataType>" type \
  "</dataType></stateVariable>"

const char AVT_ACTIONS[] PROGMEM =
    ACT("SetAVTransportURI",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("CurrentURI", "in", "AVTransportURI")
                     ARG("CurrentURIMetaData", "in", "AVTransportURIMetaData")))
    ACT("GetCurrentTransportActions",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
             ARG("Actions", "out", "CurrentTransportActions")))
    ACT("GetTransportInfo",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("CurrentTransportState", "out", "TransportState")
                     ARG("CurrentTransportStatus", "out", "TransportStatus")
                         ARG("CurrentSpeed", "out", "TransportPlaySpeed")))
    ACT("GetPositionInfo",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("Track", "out", "CurrentTrack")
                     ARG("TrackDuration", "out", "CurrentTrackDuration")
                         ARG("TrackMetaData", "out", "CurrentTrackMetaData")
                             ARG("TrackURI", "out", "CurrentTrackURI")
                                 ARG("RelTime", "out", "RelativeTimePosition")
                                     ARG("AbsTime", "out", "AbsoluteTimePosition")
                                         ARG("RelCount", "out", "RelativeCounterPosition")
                                             ARG("AbsCount", "out", "AbsoluteCounterPosition")))
    ACT("GetMediaInfo",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("NrTracks", "out", "NumberOfTracks")
                     ARG("MediaDuration", "out", "CurrentMediaDuration")
                         ARG("CurrentURI", "out", "AVTransportURI")
                             ARG("CurrentURIMetaData", "out", "AVTransportURIMetaData")
                                 ARG("NextURI", "out", "NextAVTransportURI")
                                     ARG("NextURIMetaData", "out", "NextAVTransportURIMetaData")
                                         ARG("PlayMedium", "out", "PlaybackStorageMedium")
                                             ARG("RecordMedium", "out", "RecordStorageMedium")
                                                 ARG("WriteStatus", "out", "RecordMediumWriteStatus")))
    ACT("GetTransportSettings",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("PlayMode", "out", "CurrentPlayMode")
                     ARG("RecQualityMode", "out", "CurrentRecordQualityMode")))
    ACT("GetDeviceCapabilities",
        ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                 ARG("PlayMedia", "out", "PossiblePlaybackStorageMedia")
                     ARG("RecMedia", "out", "PossibleRecordStorageMedia")
                         ARG("RecQualityModes", "out", "PossibleRecordQualityModes")))
    ACT("Play", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                         ARG("Speed", "in", "TransportPlaySpeed")))
    ACT("Pause", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")))
    ACT("Stop", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")));

const char AVT_VARS[] PROGMEM =
    EVAR("LastChange", "string") VAR("CurrentTransportActions", "string") VAR("A_ARG_TYPE_InstanceID", "ui4")
        VAR("TransportState", "string") VAR("TransportStatus", "string")
            VAR("TransportPlaySpeed", "string") VAR("AVTransportURI", "string")
                VAR("AVTransportURIMetaData", "string")
                    VAR("NextAVTransportURI", "string")
                        VAR("NextAVTransportURIMetaData", "string")
                            VAR("CurrentTrack", "ui4")
                                VAR("CurrentTrackDuration", "string")
                                    VAR("CurrentTrackMetaData", "string")
                                        VAR("CurrentTrackURI", "string")
                                            VAR("RelativeTimePosition", "string")
                                                VAR("AbsoluteTimePosition", "string")
                                                    VAR("RelativeCounterPosition", "i4")
                                                        VAR("AbsoluteCounterPosition", "i4")
                                                            VAR("NumberOfTracks", "ui4")
                                                                VAR("CurrentMediaDuration", "string")
                                                                    VAR("PlaybackStorageMedium", "string")
                                                                        VAR("RecordStorageMedium", "string")
                                                                            VAR("RecordMediumWriteStatus", "string")
                                                                                VAR("CurrentPlayMode", "string")
                                                                                    VAR("CurrentRecordQualityMode", "string")
                                                                                        VAR("PossiblePlaybackStorageMedia", "string")
                                                                                            VAR("PossibleRecordStorageMedia", "string")
                                                                                                VAR("PossibleRecordQualityModes", "string");

const char RC_ACTIONS[] PROGMEM =
    ACT("GetVolume", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                              ARG("Channel", "in", "A_ARG_TYPE_Channel")
                                  ARG("CurrentVolume", "out", "Volume")))
    ACT("SetVolume", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                              ARG("Channel", "in", "A_ARG_TYPE_Channel")
                                  ARG("DesiredVolume", "in", "Volume")))
    ACT("GetMute", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                            ARG("Channel", "in", "A_ARG_TYPE_Channel")
                                ARG("CurrentMute", "out", "Mute")))
    ACT("SetMute", ARGS(ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
                            ARG("Channel", "in", "A_ARG_TYPE_Channel")
                                ARG("DesiredMute", "in", "Mute")));

const char RC_VARS[] PROGMEM =
    EVAR("LastChange", "string") VAR("A_ARG_TYPE_InstanceID", "ui4")
        VAR("A_ARG_TYPE_Channel", "string") VAR("Volume", "ui2")
            VAR("Mute", "boolean");

const char CM_ACTIONS[] PROGMEM =
    ACT("GetProtocolInfo", ARGS(ARG("Source", "out", "SourceProtocolInfo")
                                    ARG("Sink", "out", "SinkProtocolInfo")))
    ACT("GetCurrentConnectionIDs",
        ARGS(ARG("ConnectionIDs", "out", "CurrentConnectionIDs")))
    ACT("GetCurrentConnectionInfo",
        ARGS(ARG("ConnectionID", "in", "A_ARG_TYPE_ConnectionID")
                 ARG("RcsID", "out", "A_ARG_TYPE_RcsID")
                     ARG("AVTransportID", "out", "A_ARG_TYPE_AVTransportID")
                         ARG("ProtocolInfo", "out", "A_ARG_TYPE_ProtocolInfo")
                             ARG("PeerConnectionManager", "out", "A_ARG_TYPE_ConnectionManager")
                                 ARG("PeerConnectionID", "out", "A_ARG_TYPE_ConnectionID")
                                     ARG("Direction", "out", "A_ARG_TYPE_Direction")
                                         ARG("Status", "out", "A_ARG_TYPE_ConnectionStatus")));

const char CM_VARS[] PROGMEM =
    EVAR("SourceProtocolInfo", "string") EVAR("SinkProtocolInfo", "string")
        EVAR("CurrentConnectionIDs", "string")
            VAR("A_ARG_TYPE_ConnectionID", "i4") VAR("A_ARG_TYPE_RcsID", "i4")
                VAR("A_ARG_TYPE_AVTransportID", "i4")
                    VAR("A_ARG_TYPE_ProtocolInfo", "string")
                        VAR("A_ARG_TYPE_ConnectionManager", "string")
                            VAR("A_ARG_TYPE_Direction", "string")
                                VAR("A_ARG_TYPE_ConnectionStatus", "string");

/*
 * What this renderer will accept, advertised exactly.
 *
 * MP3 and AAC over plain http, because those are the two decoders in the image
 * and https has no room for a second TLS session. The usual thing to put here
 * is a wildcard or a list copied from a desktop renderer; a controller that
 * reads it then offers FLAC, sends it, and the speaker fails after the fact.
 * This list is short and true.
 */


// ================================================================== SOAP =====

void handleAvTransport(ControlSocket &client, const char *action,
                       char *body) {
  if (strcmp(action, "SetAVTransportURI") == 0) {
    // Read the title before moving the URI over the SOAP envelope.
    char title[DLNA_TITLE_MAX] = "";
    const char *metadata = strstr(body, "CurrentURIMetaData");
    if (metadata) {
      char meta[768];
      bool cdata = false;
      if (xmlValue(body, "CurrentURIMetaData", meta, sizeof(meta), true, &cdata)) {
        if (!cdata) xmlUnescape(meta);
        if (xmlValue(meta, "title", title, sizeof(title))) xmlUnescape(title);
      }
    }
    // Reuse the request body as the extraction buffer. Its encoded form may
    // use up to six bytes per character, so apply the URL limit after decoding.
    char *uri = body;
    bool cdata = false;
    if (!xmlValue(body, "CurrentURI", uri, strlen(body) + 1, false, &cdata) || !uri[0]) {
      sendSoapFault(client, 402, "Invalid Args");
      return;
    }
    if (!cdata) xmlUnescape(uri);
    if (!uriAcceptable(uri)) {
      LOGLN("[dlna] refusing an unsupported media URI");
      // 714 is "illegal MIME-type" in the AVTransport table, and is the closest
      // the specification has to "I cannot fetch that".
      sendSoapFault(client, 714,
                    "Only plain http:// media without credentials is supported");
      return;
    }
    if (strcmp(currentUri, uri) != 0) net_radio_stop_cast();
    copyString(currentUri, sizeof(currentUri), uri);

    copyString(currentTitle, sizeof(currentTitle), title);
    LOGF("[dlna] SetAVTransportURI (%u bytes, %s)\n", (unsigned)strlen(currentUri),
         currentTitle[0] ? currentTitle : "no title");
    sendSoapOk(client, "AVTransport", "SetAVTransportURI", "");
    markChanged();
    return;
  }

  if (strcmp(action, "Play") == 0) {
    if (!currentUri[0]) {
      sendSoapFault(client, 701, "No media set");
      return;
    }
    if (!startPlayback()) {
      sendSoapFault(client, 701, "Transport is not available");
      return;
    }
    sendSoapOk(client, "AVTransport", "Play", "");
    markChanged();
    return;
  }

  if (strcmp(action, "Stop") == 0) {
    net_radio_stop_cast();
    sendSoapOk(client, "AVTransport", "Stop", "");
    markChanged();
    return;
  }

  if (strcmp(action, "Pause") == 0) {
    /*
     * Pause is a stop, and it is reported as a stop.
     *
     * A live http stream has nothing to pause: there is no seek back to where
     * the buffer was, and holding the socket open with a full ring only means a
     * server timeout instead. Answering PAUSED_PLAYBACK and then behaving like
     * a stop is the version of this that makes a controller's progress bar lie.
     */
    net_radio_stop_cast();
    sendSoapOk(client, "AVTransport", "Pause", "");
    markChanged();
    return;
  }

  if (strcmp(action, "GetTransportInfo") == 0) {
    char args[180];
    snprintf(args, sizeof(args),
             "<CurrentTransportState>%s</CurrentTransportState>"
             "<CurrentTransportStatus>%s</CurrentTransportStatus>"
             "<CurrentSpeed>1</CurrentSpeed>",
             transportName(currentTransport()),
             net_radio_cast_state(currentUri) == RADIO_ERROR ? "ERROR_OCCURRED" : "OK");
    sendSoapOk(client, "AVTransport", "GetTransportInfo", args);
    return;
  }

  if (strcmp(action, "GetPositionInfo") == 0) {
    /*
     * Duration is 0:00:00 and that is the honest answer.
     *
     * This renderer plays a stream it is reading as it goes. It does not know
     * how long the media is, it cannot seek, and a controller that is told a
     * duration draws a scrub bar that does nothing. Zero is the specification's
     * way of saying "not applicable", and controllers handle it.
     *
     * RelTime is real: how long this connection has been playing.
     */
    RadioStatus r;
    net_radio_snapshot(&r);
    uint32_t elapsed = 0;
    if (currentTransport() == DLNA_PLAYING && r.playingSince)
      elapsed = (millis() - r.playingSince) / 1000;
    char rel[16];
    formatDuration(rel, sizeof(rel), elapsed);
    const char *prefix = currentUri[0] ?
        "<Track>1</Track>" : "<Track>0</Track>";
    char first[128];
    char last[200];
    snprintf(first, sizeof(first),
        "%s<TrackDuration>0:00:00</TrackDuration>"
        "<TrackMetaData></TrackMetaData><TrackURI>", prefix);
    snprintf(last, sizeof(last),
        "</TrackURI><RelTime>%s</RelTime><AbsTime>NOT_IMPLEMENTED</AbsTime>"
        "<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>", rel);
    sendSoapOk(client, "AVTransport", "GetPositionInfo", first, currentUri, last);
    return;
  }

  if (strcmp(action, "GetMediaInfo") == 0) {
    sendSoapOk(client, "AVTransport", "GetMediaInfo",
        currentUri[0] ?
            "<NrTracks>1</NrTracks><MediaDuration>0:00:00</MediaDuration><CurrentURI>" :
            "<NrTracks>0</NrTracks><MediaDuration>0:00:00</MediaDuration><CurrentURI>",
        currentUri, "</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>"
        "<NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
        "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED"
        "</RecordMedium><WriteStatus>NOT_IMPLEMENTED</WriteStatus>");
    return;
  }

  if (strcmp(action, "GetCurrentTransportActions") == 0) {
    const char *args = !currentUri[0] ? "<Actions/>" :
        currentTransport() == DLNA_PLAYING ? "<Actions>Stop,Pause</Actions>" :
                                             "<Actions>Play,Stop</Actions>";
    sendSoapOk(client, "AVTransport", action, args);
    return;
  }

  if (strcmp(action, "GetTransportSettings") == 0) {
    sendSoapOk(client, "AVTransport", "GetTransportSettings",
               "<PlayMode>NORMAL</PlayMode>"
               "<RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>");
    return;
  }

  if (strcmp(action, "GetDeviceCapabilities") == 0) {
    sendSoapOk(client, "AVTransport", "GetDeviceCapabilities",
               "<PlayMedia>NETWORK,HDD</PlayMedia>"
               "<RecMedia>NOT_IMPLEMENTED</RecMedia>"
               "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>");
    return;
  }

  /*
   * Everything else is refused by name rather than ignored.
   *
   * Seek, Next, Previous and the record actions are the ones controllers try.
   * 701 is "transition not available", which is exactly true of a seek on a
   * stream being read as it arrives, and a controller that gets it stops
   * offering the button.
   */
  sendSoapFault(client, 701, "Not supported by this renderer");
}

void handleRenderingControl(ControlSocket &client, const char *action,
                            const char *body) {
  if (strcmp(action, "GetVolume") == 0) {
    char args[64];
    snprintf(args, sizeof(args), "<CurrentVolume>%u</CurrentVolume>",
             (unsigned)toUpnpVolume(net_radio_volume()));
    sendSoapOk(client, "RenderingControl", "GetVolume", args);
    return;
  }
  if (strcmp(action, "SetVolume") == 0) {
    char value[8];
    if (!xmlValue(body, "DesiredVolume", value, sizeof(value))) {
      sendSoapFault(client, 402, "Invalid Args");
      return;
    }
    const uint8_t want = fromUpnpVolume((uint8_t)constrain(atoi(value), 0, 100));
    net_radio_set_volume(want);
    muted = false;
    sendSoapOk(client, "RenderingControl", "SetVolume", "");
    markChanged();
    return;
  }
  if (strcmp(action, "GetMute") == 0) {
    char args[48];
    snprintf(args, sizeof(args), "<CurrentMute>%d</CurrentMute>", muted ? 1 : 0);
    sendSoapOk(client, "RenderingControl", "GetMute", args);
    return;
  }
  if (strcmp(action, "SetMute") == 0) {
    char value[8];
    if (!xmlValue(body, "DesiredMute", value, sizeof(value))) {
      sendSoapFault(client, 402, "Invalid Args");
      return;
    }
    const bool want = value[0] == '1' || value[0] == 't' || value[0] == 'T';
    if (want && !muted) {
      volumeBeforeMute = net_radio_volume();
      net_radio_set_volume(0);
    } else if (!want && muted) {
      net_radio_set_volume(volumeBeforeMute);
    }
    muted = want;
    sendSoapOk(client, "RenderingControl", "SetMute", "");
    markChanged();
    return;
  }
  sendSoapFault(client, 701, "Not supported by this renderer");
}

void handleConnectionManager(ControlSocket &client, const char *action) {
  if (strcmp(action, "GetProtocolInfo") == 0) {
    char args[sizeof(SINK_PROTOCOL_INFO) + 32];
    snprintf(args, sizeof(args), "<Source></Source><Sink>%s</Sink>",
             (const char *)FPSTR(SINK_PROTOCOL_INFO));
    sendSoapOk(client, "ConnectionManager", "GetProtocolInfo", args);
    return;
  }
  if (strcmp(action, "GetCurrentConnectionIDs") == 0) {
    sendSoapOk(client, "ConnectionManager", "GetCurrentConnectionIDs",
               "<ConnectionIDs>0</ConnectionIDs>");
    return;
  }
  if (strcmp(action, "GetCurrentConnectionInfo") == 0) {
    sendSoapOk(client, "ConnectionManager", "GetCurrentConnectionInfo",
               "<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
               "<ProtocolInfo></ProtocolInfo>"
               "<PeerConnectionManager></PeerConnectionManager>"
               "<PeerConnectionID>-1</PeerConnectionID>"
               "<Direction>Input</Direction><Status>OK</Status>");
    return;
  }
  sendSoapFault(client, 701, "Not supported by this renderer");
}

// ============================================================== eventing =====

void handleSubscribe(ControlSocket &client, const Request &req,
                     EventService service) {
  char extra[140];

  // A renewal carries SID and no CALLBACK.
  if (req.sid[0]) {
    for (auto &s : subs) {
      if (s.used && s.service == service && strcmp(s.sid, req.sid) == 0) {
        s.expiresAt = millis() + SUBSCRIPTION_SECS * 1000UL;
        snprintf(extra, sizeof(extra), "SID: %s\r\nTIMEOUT: Second-%u\r\n",
                 s.sid, (unsigned)SUBSCRIPTION_SECS);
        sendResponse(client, 200, nullptr, "", extra);
        return;
      }
    }
    // Renewing something we have forgotten. 412 is what tells the controller to
    // subscribe again rather than to keep renewing into the void.
    sendResponse(client, 412, nullptr, "");
    return;
  }

  sockaddr_in callback;
  if (!callbackAddress(req.callback, callback)) {
    sendResponse(client, 412, nullptr, "");
    return;
  }

  Subscription *slot = nullptr;
  for (auto &s : subs) {
    if (!s.used) {
      slot = &s;
      break;
    }
  }
  if (!slot) {
    // Full. 503 rather than dropping the oldest: a controller that is told no
    // retries, and evicting a working subscription to serve a new one makes the
    // first controller silently stale.
    sendResponse(client, 503, nullptr, "");
    return;
  }

  slot->used = true;
  slot->service = service;
  slot->seq = 0;
  slot->expiresAt = millis() + SUBSCRIPTION_SECS * 1000UL;
  copyString(slot->callback, sizeof(slot->callback), req.callback);
  snprintf(slot->sid, sizeof(slot->sid), "uuid:%08x-0000-4000-8000-%08x%04x",
           (unsigned)millis(), (unsigned)esp_random(),
           (unsigned)(esp_random() & 0xFFFF));

  snprintf(extra, sizeof(extra), "SID: %s\r\nTIMEOUT: Second-%u\r\n", slot->sid,
           (unsigned)SUBSCRIPTION_SECS);
  sendResponse(client, 200, nullptr, "", extra);

  // The specification wants an initial event with the complete current state,
  // so a controller knows what it has subscribed to without asking.
  slot->notifyPending = true;
  LOGF("[dlna] subscribed %s -> %s\n", req.path, slot->callback);
}

void handleUnsubscribe(ControlSocket &client, const Request &req) {
  for (auto &s : subs) {
    if (s.used && strcmp(s.sid, req.sid) == 0) {
      if (notifying == &s) dropNotify();
      s.used = false;
      sendResponse(client, 200, nullptr, "");
      return;
    }
  }
  sendResponse(client, 412, nullptr, "");
}

// ================================================================ requests ===

const char *soapActionName(const char *header) {
  const char *hash = strrchr(header, '#');
  if (!hash) return "";
  static char name[64];
  copyString(name, sizeof(name), hash + 1);
  size_t n = strlen(name);
  while (n && (isspace((unsigned char)name[n - 1]) || name[n - 1] == '"'))
    name[--n] = '\0';
  return name;
}

void serveRequest(ControlSocket &client, const Request &req, char *body) {
  writeDeadline = millis() + 80;
  headOnly = strcmp(req.method, "HEAD") == 0;
  closeResponse = req.close;

  if (req.userAgent[0]) copyString(controllerName, sizeof(controllerName),
                                   req.userAgent);

  const bool isGet = strcmp(req.method, "GET") == 0 ||
                     strcmp(req.method, "HEAD") == 0;

  if (isGet && strcmp(req.path, "/desc.xml") == 0) {
    serveDeviceDescription(client);
  } else if (isGet && strcmp(req.path, "/scpd/avt.xml") == 0) {
    serveScpd(client, (const char *)FPSTR(AVT_ACTIONS),
              (const char *)FPSTR(AVT_VARS));
  } else if (isGet && strcmp(req.path, "/scpd/rc.xml") == 0) {
    serveScpd(client, (const char *)FPSTR(RC_ACTIONS),
              (const char *)FPSTR(RC_VARS));
  } else if (isGet && strcmp(req.path, "/scpd/cm.xml") == 0) {
    serveScpd(client, (const char *)FPSTR(CM_ACTIONS),
              (const char *)FPSTR(CM_VARS));
  } else if (strcmp(req.method, "POST") == 0 &&
             strncmp(req.path, "/ctrl/", 6) == 0) {
    const char *action = soapActionName(req.soapAction);
    soapRequests++;
    lastActionAt = millis();
    if (strcmp(req.path, "/ctrl/avt") == 0) {
      handleAvTransport(client, action, body);
    } else if (strcmp(req.path, "/ctrl/rc") == 0) {
      handleRenderingControl(client, action, body);
    } else if (strcmp(req.path, "/ctrl/cm") == 0) {
      handleConnectionManager(client, action);
    } else {
      sendResponse(client, 404, "text/plain", "no such service");
    }
  } else if (strcmp(req.method, "SUBSCRIBE") == 0) {
    if (strcmp(req.path, "/evt/avt") == 0) handleSubscribe(client, req, EVENT_TRANSPORT);
    else if (strcmp(req.path, "/evt/rc") == 0) handleSubscribe(client, req, EVENT_RENDERING);
    else if (strcmp(req.path, "/evt/cm") == 0) handleSubscribe(client, req, EVENT_CONNECTION);
    else sendResponse(client, 412, nullptr, "");
  } else if (strcmp(req.method, "UNSUBSCRIBE") == 0) {
    handleUnsubscribe(client, req);
  } else {
    sendResponse(client, 404, "text/plain", "not found");
  }

}

void finishRequest(bool valid) {
  Parked &slot = *input.slot;
  if (valid) {
    char empty[] = "";
    serveRequest(slot.client, input.req, input.body ? input.body : empty);
  } else if (slot.client.fd() >= 0) {
    writeDeadline = millis() + 20;
    headOnly = false;
    closeResponse = true;
    sendResponse(slot.client, 400, nullptr, nullptr);
  }
  if (!valid || input.req.close) slot.client.stop();
  slot.deadline = millis() + IDLE_MS;
  resetRequest();
}

void readRequest() {
  Parked &slot = *input.slot;
  if ((int32_t)(millis() - slot.deadline) >= 0) {
    slot.client.stop();
    resetRequest();
    return;
  }

  // Peek once to find where headers end. Consume only those bytes so the
  // body's first byte (or a pipelined request) remains on the socket.
  char bytes[512];
  if (!input.headersDone) {
    const int n = recv(slot.client.fd(), bytes, sizeof(bytes), MSG_DONTWAIT | MSG_PEEK);
    if (n <= 0) {
      if (n == 0 || !wouldBlock()) { slot.client.stop(); resetRequest(); }
      return;
    }
    int used = 0;
    while (used < n && !input.headersDone) {
      const char c = bytes[used++];
      if (++input.headersRead > 4096 ||
          input.lineUsed == sizeof(input.line) - 1 || c == '\0') {
        finishRequest(false);
        return;
      }
      if (c != '\n') {
        input.line[input.lineUsed++] = c;
        continue;
      }
      if (input.lineUsed && input.line[input.lineUsed - 1] == '\r') input.lineUsed--;
      input.line[input.lineUsed] = '\0';
      input.lineUsed = 0;
      if (input.req.method[0] && input.line[0] == '\0') input.headersDone = true;
      else if (!processLine(input.req, input.line)) { finishRequest(false); return; }
    }
    if (recv(slot.client.fd(), bytes, used, MSG_DONTWAIT) != used) {
      slot.client.stop();
      resetRequest();
      return;
    }
    if (!input.headersDone) return;

    const char *action = soapActionName(input.req.soapAction);
    if (input.req.contentLength && (strcmp(action, "SetAVTransportURI") == 0 ||
        strcmp(action, "SetVolume") == 0 || strcmp(action, "SetMute") == 0)) {
      input.bodyKeep = min(input.req.contentLength, REQUEST_BODY_MAX - 1);
      input.body = (char *)board_alloc(input.bodyKeep + 1, true);
      if (!input.body) {
        writeDeadline = millis() + 20;
        headOnly = false;
        closeResponse = true;
        sendResponse(slot.client, 503, nullptr, nullptr);
        slot.client.stop();
        resetRequest();
        return;
      }
      input.body[input.bodyKeep] = '\0';
    }
    if (input.req.expectContinue && input.req.contentLength) {
      writeDeadline = millis() + 20;
      if (!writeResponse(slot.client, "HTTP/1.1 100 Continue\r\n\r\n")) {
        resetRequest();
        return;
      }
    }
  }

  size_t budget = 2048;
  while (input.bodyRead < input.req.contentLength && budget) {
    const bool keep = input.bodyRead < input.bodyKeep;
    const size_t left = (keep ? input.bodyKeep : input.req.contentLength) - input.bodyRead;
    char *dest = keep ? input.body + input.bodyRead : bytes;
    const size_t want = min(budget, min(left, keep ? budget : sizeof(bytes)));
    const int n = recv(slot.client.fd(), dest, want, MSG_DONTWAIT);
    if (n <= 0) {
      if (n == 0 || !wouldBlock()) { slot.client.stop(); resetRequest(); }
      return;
    }
    input.bodyRead += n;
    budget -= n;
  }
  if (input.bodyRead == input.req.contentLength) finishRequest(true);
}

void serviceHttp() {
  const uint32_t now = millis();
  for (size_t i = 0; i < PARKED_MAX; i++) {
    Parked &slot = parked[(nextClient + i) % PARKED_MAX];
    if (slot.client.fd() < 0 || &slot == input.slot) continue;
    char byte;
    const int n = recv(slot.client.fd(), &byte, 1, MSG_DONTWAIT | MSG_PEEK);
    if (n == 0 || (n < 0 && !wouldBlock()) ||
        (int32_t)(now - slot.deadline) >= 0) {
      slot.client.stop();
    } else if (n > 0 && !input.slot) {
      input = HttpInput{};
      input.slot = &slot;
      slot.deadline = now + REQUEST_TIMEOUT_MS;
      nextClient = (nextClient + i + 1) % PARKED_MAX;
      break;
    }
  }
  for (auto &slot : parked) {
    if (slot.client.fd() >= 0) continue;
    const int fd = accept(http, nullptr, nullptr);
    if (fd >= 0) {
      int noDelay = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));
      slot.client.set(fd);
      slot.deadline = now + IDLE_MS;
    }
    break;
  }
  if (input.slot) readRequest();
}

// ==================================================================== SSDP ===

bool httpBegin() {
  http = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (http < 0) return false;
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr.s_addr = (uint32_t)advertisedIp;
  int reuse = 1;
  return setsockopt(http, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0 &&
         fcntl(http, F_SETFL, O_NONBLOCK) == 0 &&
         bind(http, (sockaddr *)&local, sizeof(local)) == 0 &&
         listen(http, PARKED_MAX) == 0;
}

bool ssdpBegin() {
  ssdp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (ssdp < 0) return false;
  int reuse = 1;
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(SSDP_PORT);
  ip_mreq group{};
  inet_pton(AF_INET, SSDP_MULTICAST, &group.imr_multiaddr);
  group.imr_interface.s_addr = (uint32_t)advertisedIp;
  if (setsockopt(ssdp, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0 &&
      bind(ssdp, (sockaddr *)&local, sizeof(local)) == 0 &&
      setsockopt(ssdp, IPPROTO_IP, IP_MULTICAST_IF, &group.imr_interface,
                 sizeof(group.imr_interface)) == 0 &&
      setsockopt(ssdp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) == 0)
    return true;
  close(ssdp);
  ssdp = -1;
  return false;
}

void ssdpSend(const char *payload, const sockaddr_in &to) {
  sendto(ssdp, payload, strlen(payload), MSG_DONTWAIT,
         (const sockaddr *)&to, sizeof(to));
}

/// The three identities every UPnP device answers to, plus the two services a
/// controller may search for by type.
const char *SEARCH_TARGETS[] = {
    "upnp:rootdevice",
    "urn:schemas-upnp-org:device:MediaRenderer:1",
    "urn:schemas-upnp-org:service:AVTransport:1",
    "urn:schemas-upnp-org:service:RenderingControl:1",
    "urn:schemas-upnp-org:service:ConnectionManager:1",
};

/// Queues one answer. Drops it if the queue is full, which is the right
/// failure: a controller that got no reply searches again in a moment, and a
/// queue that grows without bound is a worse problem than a missed discovery.
void ssdpQueue(const char *st, const sockaddr_in &to, uint32_t dueAt) {
  for (auto &p : pending) {
    if (p.st) continue;
    p = {st, to, dueAt};
    return;
  }
}

void ssdpRespond(const char *st, const sockaddr_in &to) {
  char usn[110];
  if (strcmp(st, uuid) == 0) snprintf(usn, sizeof(usn), "%s", uuid);
  else snprintf(usn, sizeof(usn), "%s::%s", uuid, st);

  char payload[SSDP_BYTES];
  snprintf(payload, sizeof(payload),
           "HTTP/1.1 200 OK\r\n"
           "CACHE-CONTROL: max-age=%u\r\n"
           "EXT:\r\n"
           "LOCATION: %s\r\n"
           "SERVER: %s\r\n"
           "ST: %s\r\n"
           "USN: %s\r\n"
           "\r\n",
           (unsigned)SSDP_MAX_AGE, location, serverHeader, st, usn);
  ssdpSend(payload, to);
}

void announce(bool alive) {
  sockaddr_in group{};
  group.sin_family = AF_INET;
  group.sin_port = htons(SSDP_PORT);
  inet_pton(AF_INET, SSDP_MULTICAST, &group.sin_addr);
  char usn[110];
  char payload[SSDP_BYTES];
  const char *nts = alive ? "alive" : "byebye";

  const char *nts_targets[] = {uuid, "upnp:rootdevice",
                               "urn:schemas-upnp-org:device:MediaRenderer:1",
                               "urn:schemas-upnp-org:service:AVTransport:1",
                               "urn:schemas-upnp-org:service:RenderingControl:1",
                               "urn:schemas-upnp-org:service:ConnectionManager:1"};
  for (const char *nt : nts_targets) {
    if (strcmp(nt, uuid) == 0) snprintf(usn, sizeof(usn), "%s", uuid);
    else snprintf(usn, sizeof(usn), "%s::%s", uuid, nt);
    snprintf(payload, sizeof(payload),
             "NOTIFY * HTTP/1.1\r\n"
             "HOST: %s:%u\r\n"
             "CACHE-CONTROL: max-age=%u\r\n"
             "LOCATION: %s\r\n"
             "SERVER: %s\r\n"
             "NT: %s\r\n"
             "NTS: ssdp:%s\r\n"
             "USN: %s\r\n"
             "\r\n",
             SSDP_MULTICAST, (unsigned)SSDP_PORT, (unsigned)SSDP_MAX_AGE,
             location, serverHeader, nt, nts, usn);
    ssdpSend(payload, group);
    // A burst of six datagrams back to back is exactly what a cheap switch
    // drops half of, and a lost alive is a renderer that never appears.
    delay(2);
  }
}

void serviceSsdp() {
  char packet[SSDP_BYTES];
  sockaddr_in from{};
  socklen_t fromLen = sizeof(from);
  const int len = recvfrom(ssdp, packet, sizeof(packet) - 1, MSG_DONTWAIT,
                           (sockaddr *)&from, &fromLen);
  if (len <= 0) return;
  packet[len] = '\0';

  if (strncasecmp(packet, "M-SEARCH", 8) != 0) return;

  // Pull ST and MX out of the search.
  char st[80] = "";
  uint32_t mx = 1;
  char *save;
  for (char *line = strtok_r(packet, "\r\n", &save); line;
       line = strtok_r(nullptr, "\r\n", &save)) {
    if (strncasecmp(line, "ST:", 3) == 0) {
      char *v = line + 3;
      while (*v == ' ') v++;
      copyString(st, sizeof(st), v);
    } else if (strncasecmp(line, "MX:", 3) == 0) {
      mx = (uint32_t)min(strtoul(line + 3, nullptr, 10), 5UL);
    }
  }
  if (!st[0]) return;

  /*
   * The random wait the specification asks for, capped.
   *
   * Its purpose is to stop every device on a network answering in the same
   * millisecond. With one renderer that is not a real risk, so the cap keeps
   * discovery feeling immediate while still not being zero.
   */
  uint32_t waitMs = mx ? (esp_random() % min(mx * 1000, SSDP_MX_CAP_MS)) : 0;
  const uint32_t dueAt = millis() + waitMs;

  if (strcmp(st, "ssdp:all") == 0) {
    ssdpQueue(uuid, from, dueAt);
    // Spread the six a few milliseconds apart. Sent back to back they are one
    // burst at one switch port, and a switch drops bursts.
    uint32_t stagger = dueAt;
    for (const char *target : SEARCH_TARGETS) {
      stagger += 8;
      ssdpQueue(target, from, stagger);
    }
    return;
  }
  if (strcmp(st, uuid) == 0) {
    ssdpQueue(uuid, from, dueAt);
    return;
  }
  for (const char *target : SEARCH_TARGETS) {
    if (strcmp(st, target) == 0) {
      ssdpQueue(target, from, dueAt);
      return;
    }
  }
}

/// Sends whatever is due. Called from dlna_loop(); never waits.
void servicePending() {
  const uint32_t now = millis();
  for (auto &p : pending) {
    if (!p.st || (int32_t)(now - p.dueAt) < 0) continue;
    ssdpRespond(p.st, p.to);
    p.st = nullptr;
    // One per pass. Six datagrams in one loop iteration is the burst the
    // stagger above exists to avoid.
    return;
  }
}

}  // namespace

// =================================================================== API =====

bool dlna_begin() {
  if (running) return true;
  if (!enabled || !net_radio_running() || WiFi.status() != WL_CONNECTED)
    return false;
  advertisedIp = WiFi.localIP();
  if (!advertisedIp) return false;
  buildIdentity();

  if (!httpBegin() || !ssdpBegin()) {
    if (http >= 0) close(http);
    http = -1;
    LOGLN("[dlna] could not start HTTP or join the SSDP multicast group");
    return false;
  }
  running = true;
  memset(subs, 0, sizeof(subs));
  announce(true);
  nextAlive = millis() + SSDP_ALIVE_MS;
  LOGF("[dlna] renderer up: %s on port %u, %s\n", friendlyName, (unsigned)port,
       location);
  return true;
}

void dlna_stop() {
  if (!running) return;
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() == advertisedIp)
    announce(false);
  for (auto &s : subs) s.used = false;
  for (auto &p : pending) p.st = nullptr;
  dropParked();
  dropNotify();
  notifyClient.stop();
  close(ssdp);
  ssdp = -1;
  close(http);
  http = -1;
  running = false;
  LOGLN("[dlna] renderer stopped");
}

void dlna_loop() {
  if (management_update_busy()) { dlna_stop(); return; }
  if (running && (WiFi.status() != WL_CONNECTED || WiFi.localIP() != advertisedIp))
    dlna_stop();
  if (!running) {
    // Come up as soon as the station has an address, without anything else
    // having to know when that happened -- and no more than once every five
    // seconds, so a start that cannot succeed costs nothing while it fails.
    const uint32_t now = millis();
    if (enabled && board_can(BOARD_CAP_DLNA) &&
        (int32_t)(now - nextStartAttempt) >= 0 &&
        WiFi.status() == WL_CONNECTED) {
      nextStartAttempt = now + 5000;
      dlna_begin();
    }
    return;
  }

  serviceSsdp();
  servicePending();
  serviceHttp();
  expireSubscriptions();

  // Re-announce before controllers' caches expire, or they quietly forget us.
  const uint32_t now = millis();
  if ((int32_t)(now - nextAlive) >= 0) {
    announce(true);
    nextAlive = now + SSDP_ALIVE_MS;
  }

  /*
   * Notice a change the controller did not cause.
   *
   * A stream that ends on its own, or a volume moved from the dashboard or the
   * physical buttons, has to reach the controller or its display goes stale.
   * Polling the radio's state here is what turns those into events.
   */
  if (subscriptionCount()) {
    const DlnaTransport t = currentTransport();
    const uint8_t v = toUpnpVolume(net_radio_volume());
    const bool unmutedOutsideDlna = muted && net_radio_volume() != 0;
    if (unmutedOutsideDlna) muted = false;
    if (t != lastTransport || v != lastVolume || unmutedOutsideDlna) {
      lastTransport = t;
      lastVolume = v;
      markChanged();
    }
  }

  if (notifyClient.fd() >= 0) {
    char reply[96];
    const int n = recv(notifyClient.fd(), reply, sizeof(reply), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && !wouldBlock()) ||
        (int32_t)(now - notifyDeadline) >= 0) notifyClient.stop();
  } else if (notifying) {
    sendNotify(*notifying);
  } else {
    for (auto &s : subs) {
      if (s.used && s.notifyPending) {
        sendNotify(s);
        break;
      }
    }
  }
}

bool dlna_running() { return running; }

void dlna_snapshot(DlnaStatus *out) {
  if (!out) return;
  *out = DlnaStatus{};
  out->enabled = enabled;
  out->running = running;
  out->transport = running ? currentTransport() : DLNA_STOPPED;
  copyString(out->uri, sizeof(out->uri), currentUri);
  copyString(out->title, sizeof(out->title), currentTitle);
  copyString(out->controller, sizeof(out->controller), controllerName);
  out->volume = toUpnpVolume(net_radio_volume());
  out->muted = muted;
  out->subscriptions = subscriptionCount();
  out->requests = soapRequests;
  out->lastActionAt = lastActionAt;
  out->port = port;
}

bool dlna_enabled() { return enabled; }

void dlna_set_enabled(bool on) {
  if (enabled == on) return;
  enabled = on;
  nextStartAttempt = millis();  // asking for it is a fresh start, not a retry
  if (!on) {
    dlna_stop();
    net_radio_stop_cast();
  }
  // Coming up is dlna_loop()'s job: it waits for the station, which may not
  // have an address yet when this is called from a settings save.
}

const char *dlna_friendly_name() {
  if (!friendlyName[0]) buildIdentity();
  return friendlyName;
}

#if CONSOLE_ENABLED
bool dlna_command(const char *line) {
  if (strncmp(line, "dlna", 4) != 0) return false;
  const char *arg = line + 4;
  while (*arg == ' ') arg++;

  if (strcmp(arg, "on") == 0) {
    dlna_set_enabled(true);
    LOGLN("[dlna] enabled; it comes up once the network is joined");
    return true;
  }
  if (strcmp(arg, "off") == 0) {
    dlna_set_enabled(false);
    LOGLN("[dlna] disabled");
    return true;
  }

  DlnaStatus s;
  dlna_snapshot(&s);
  LOGF("[dlna] %s, %s | port %u | %s\n", s.enabled ? "enabled" : "disabled",
       s.running ? "discoverable" : "not running", (unsigned)s.port,
       transportName(s.transport));
  if (s.uri[0]) LOGF("[dlna] uri   %s\n", s.uri);
  if (s.title[0]) LOGF("[dlna] title %s\n", s.title);
  if (s.controller[0]) LOGF("[dlna] last controller: %s\n", s.controller);
  LOGF("[dlna] %u subscription(s), %u actions served\n",
       (unsigned)s.subscriptions, (unsigned)s.requests);
  LOGF("[dlna] request body cap %u bytes, %u HTTP connections\n",
       (unsigned)REQUEST_BODY_MAX, (unsigned)PARKED_MAX);
  LOGLN("[dlna] usage: dlna | dlna on | dlna off");
  return true;
}
#else
bool dlna_command(const char *) { return false; }
#endif

#endif  // CAP_DLNA
