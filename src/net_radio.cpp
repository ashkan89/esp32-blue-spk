#include "time_shift.h"
#include "product.h"
#include "app_config.h"
#include "net_radio.h"

#include "heap_guard.h"
#include "http_chunk.h"

// Radio is enabled on both supported boards. Only WROVER uses PSRAM history.
// CAP_NET_RADIO retains a compile-time stub option for custom hardware builds.
#if CAP_NET_RADIO

#include <Arduino.h>
#include <NetworkClientSecure.h>
#include <new>
#include <memory>
#include <lwip/sockets.h>
#include <limits.h>
#include <atomic>
#include <Preferences.h>
#include <WiFi.h>
#include <string.h>

#include "AudioTools.h"
#include "AudioTools/AudioCodecs/CodecAACHelix.h"
#include "AudioTools/AudioCodecs/CodecMP3Helix.h"
#include "AudioTools/Communication/AudioHttp.h"

#include "board_caps.h"
#include "audio_eq.h"
#include "audio_probe.h"
#include "management.h"
#include "df_player.h"
#include "player_state.h"
#include "voice.h"

using namespace audio_tools;

namespace {

/*
 * The jitter buffer, and when it exists.
 *
 * 20 kB holds about a second and a quarter of a 128 kbps stream -- enough to
 * ride out the pauses a domestic connection produces, not enough to hide a
 * genuinely inadequate one, which is the right place for that line to sit.
 *
 * It is allocated when a stream starts and freed when it ends, and that is not
 * a detail. This buffer, the socket chunk and the decoder feed together are
 * over 20 kB, and holding them from boot on a speaker that may never play a
 * station costs the firmware updater its TLS handshake: the check in
 * management.cpp wants 60 kB free and a 34 kB contiguous block, and a 24 kB
 * allocation made early sits in the middle of the heap splitting exactly the
 * block the handshake needs. Idle radio now costs nothing at all.
 */
const size_t RING_BYTES_MIN = 20 * 1024;

/*
 * The ring a board without PSRAM falls back to when the full one is what
 * stands between the stream and its heap floor.
 *
 * 12 kB is three quarters of a second at 128 kbps. That is thin for a distant
 * Icecast station and plenty for a file pushed across the room by a UPnP
 * controller, which is what a WROOM in this situation is almost always
 * playing: with the renderer (12.5 kB resident), the dashboard polling and
 * the radio task's own stack all in internal heap, the WROOM has been
 * measured at 64-71 kB free at the moment Play arrives, and the stream
 * needs ~67 kB with the 20 kB ring. Eight kilobytes is the difference between
 * "refusing to start" and playing. The full ring is still used whenever the
 * heap allows it; this is the second choice, taken only after the first is
 * known not to fit, and it is logged when it happens.
 */
const size_t RING_BYTES_TIGHT = 12 * 1024;

/*
 * What the ring is allowed to grow to when there is external RAM to put it in.
 *
 * 512 kB is about half a minute of a 128 kbps stream. There is far more
 * external RAM than that going spare, and the number is not larger for a
 * reason worth stating: past roughly half a minute a domestic connection's
 * problems have stopped being pauses and started being outages, and an outage
 * is better reported than buffered through. Spending four megabytes here would
 * use the memory without improving anything.
 *
 * The WROOM never sees this. board_buffer_budget() clamps to what is actually
 * allocatable, and with no PSRAM that is the internal heap minus its reserve,
 * which lands back at RING_BYTES_MIN.
 */
const size_t RING_BYTES_PSRAM = 512 * 1024;

/// The ring this stream got. Decided in arenaAcquire() from what the board can
/// actually spare, and constant for the life of the arena.
size_t ringBytes = RING_BYTES_MIN;

/*
 * How full the ring has to be before decoding starts.
 *
 * A percentage alone was right when the ring was always 20 kB and became wrong
 * the moment it could be 256 kB: 55% of the larger ring is nine seconds of
 * silence after every station change, which is not resilience, it is a fault
 * report. So the prebuffer is the smaller of the percentage and a fixed byte
 * count -- the ring gets big for resilience, the wait stays short.
 *
 * 11 kB is about seven tenths of a second at 128 kbps, which is what the 20 kB
 * ring's 55% always was. Startup feel is unchanged on both boards; only the
 * depth behind it grows.
 */
const uint8_t PREBUFFER_PERCENT = 55;
const size_t PREBUFFER_MAX_BYTES = 11 * 1024;

size_t prebufferBytes() {
  const size_t pct = ringBytes * PREBUFFER_PERCENT / 100;
  return pct < PREBUFFER_MAX_BYTES ? pct : PREBUFFER_MAX_BYTES;
}

/*
 * How much is read from the socket in one go.
 *
 * Two MTUs where there is external RAM to hold them: larger reads made no
 * measurable difference to the buffer level, and every byte of this is
 * resident for the whole stream.
 *
 * One MTU on a board without it, and the halving is worth 2,920 bytes rather
 * than 1,460 -- the same number sizes the arena's socket chunk AND the buffer
 * ICYStream keeps inside itself. On a WROOM in Wi-Fi mode with the dashboard
 * and the UPnP renderer up, that is most of the difference between a stream
 * the decoder fits beside and one it does not. A read is still a whole segment,
 * so nothing is read more often than the network delivers it.
 */
#if BOARD_EXPECTS_PSRAM
const size_t READ_CHUNK = 1460 * 2;
#else
const size_t READ_CHUNK = 1460;
#endif

/// How much encoded audio is handed to the decoder at a time. Small enough that
/// the socket gets looked at often, large enough to amortise the call.
const size_t DECODE_CHUNK = 1024;

/*
 * The reconnect backoff.
 *
 * Doubling from two seconds to a minute and then staying there, forever. The
 * ceiling matters more than the curve: a station that is down for an hour must
 * not leave the speaker silent once it comes back, and nobody is watching, so
 * the cost of trying again every minute for an hour is nothing at all.
 */
const uint32_t RECONNECT_MIN_MS = 2000;
const uint32_t RECONNECT_MAX_MS = 60000;

/// How long to wait for the reply headers before calling a station unreachable.
const uint32_t CONNECT_TIMEOUT_MS = 12000;

/*
 * How much heap a stream needs before it is allowed to try.
 *
 * This is not a safety margin, it is a hard lesson. Opening a stream allocates
 * a socket, a read buffer, the 22 kB arena and a ~30 kB decoder -- and the
 * layers underneath allocate too, invisibly: esp_vfs_select() creates a
 * semaphore per call, and when that allocation fails the IDF does not return an
 * error, it asserts and panics. A firmware that runs out of heap inside the
 * HTTP client does not fail to play a station, it reboots -- and if the station
 * was set to resume at boot, it reboots again.
 *
 * So the check happens here, where it can be reported, rather than there, where
 * it is fatal. The numbers are what a connect plus a decoder actually needs
 * with room for the network stack to breathe underneath it.
 */
const uint32_t STREAM_HEAP_FLOOR = 70000;
const uint32_t STREAM_BLOCK_FLOOR = 26000;

/*
 * What the decoder needs AFTER the connection is up and the arena is in.
 *
 * These two numbers used to BE the check, and that is the shape of the bug
 * this file spent two days on. libhelix's allocator does not fail: its OOM
 * path (utils/Allocator.h, every variant) is a LOGE line followed by
 * `while(true);`. A bare spin -- on the radio task, which is pinned to loop()'s
 * core at a higher priority, so loop() never runs again. The board does not
 * panic and does not reboot: the console, the dashboard, the display and the
 * renderer all stop together and the only way out is the EN button.
 *
 * A free-heap figure and a largest-block figure cannot predict that, because
 * the decoder does not ask for one block. It asks for about ten, the largest
 * of them a little under nine kilobytes, and a heap that clears both
 * thresholds can still fail on the fourth. Measured on COM3 on 2026-09-13, a
 * WROOM with the renderer up:
 *
 *     [ledger] before the codec: 40800 free, 19444 block
 *     libhelix - allocateation failed for 5120 bytes
 *
 * 800 bytes over the old DECODER_HEAP_NEED, twice the old DECODER_BLOCK_NEED,
 * and the board was gone. So the gate is decoderMemoryFits() below, which asks
 * the heap the question it is actually going to be asked.
 *
 * What survives here is not a check but a target: how much runStream() leaves
 * unspent for the decoder when it chooses the ring, so that the probe a few
 * lines later usually says yes. Being a little wrong costs a smaller jitter
 * buffer or one refused start, not a board.
 *
 * The MP3 figure is measured. With the probe in and the renderer lending its
 * regions back, a WROOM got the decoder in and the probe reported the cost
 * itself: 32,476 bytes, in about ten pieces (COM3, 2026-09-13). 36,000 is that
 * with room. And the reason 40,800 free was not enough on the run before was
 * never the total -- it was that the largest free block had fallen to 19,444
 * and the pieces would not fit in it. Which is exactly the thing a number
 * cannot see and decoderMemoryFits() can.
 *
 * AAC is not measured here because nothing in the test material was AAC. Its
 * state is larger than MP3's and its PCM buffer is 8 kB rather than 5, so the
 * figure is scaled from the MP3 measurement; the probe is what actually
 * decides, so an error costs a ring size.
 */
const uint32_t DECODER_RESERVE_MP3 = 36000;
const uint32_t DECODER_RESERVE_AAC = 44000;

/*
 * And what has to survive the decoder, on a board with no external RAM.
 *
 * The ring is chosen so that this much is still free once everything is in.
 * It is not slack: the dashboard's WebServer allocates a receive buffer per
 * request, lwIP allocates a pbuf per segment, and the UPnP renderer takes its
 * working regions (a little under eight kilobytes, in six pieces) every time a
 * controller polls it -- which, while something is playing, is about once a
 * second. A stream that starts by spending the last of the heap is a stream
 * that plays for ten seconds and then takes the board down with it, in
 * somebody else's code and with somebody else's error message.
 *
 * 22,000 is measured rather than chosen. The soak on 2026-09-13 crashed twice
 * with roughly nine kilobytes of byte-addressable heap left -- once in newlib's
 * float formatter, once in the network stack -- and ran clean above twenty.
 */
const uint32_t STREAM_WORKING_RESERVE = 22000;

/*
 * Free heap, counted the way the things that need it will spend it.
 *
 * ESP.getFreeHeap() is heap_caps_get_free_size(MALLOC_CAP_INTERNAL), and on a
 * classic ESP32 that includes the leftover of the IRAM pool -- about five
 * kilobytes here, reachable only by aligned 32-bit instructions. Nothing that
 * runs after this point can put a byte in it: not a pbuf, not the dashboard's
 * receive buffer, not the renderer's working regions, not newlib's float
 * formatter. Sizing a reserve against a number that includes it means
 * reserving five kilobytes that are not there, and what that looks like in
 * practice is
 *
 *     assert failed: mprec.c:783 (Balloc succeeded)
 *
 * -- newlib asserting inside printf because a malloc for a float conversion
 * failed. A panic and a reboot, from a log line (COM3, 2026-09-13).
 *
 * So the arithmetic below asks for MALLOC_CAP_8BIT too. The older floors in
 * this file are deliberately left on ESP.getFreeHeap(): they were calibrated
 * against that number, and making them five kilobytes stricter would refuse
 * streams that have been playing for months.
 */
uint32_t usableFree() {
  return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
uint32_t usableLargest() {
  return (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                    MALLOC_CAP_8BIT);
}

/// The smallest ring this firmware will play through. About half a second at
/// 128 kbps -- thin for an internet station on a bad evening, which is why it
/// is a floor and not a default, and ample for the LAN sources a UPnP
/// controller hands over, which is when it actually gets used.
const size_t RING_BYTES_FLOOR = 8 * 1024;

/*
 * Below this much free internal heap at Play, a board without PSRAM takes the
 * small ring (RING_BYTES_TIGHT) rather than the full one.
 *
 * Measured on the WROOM, 2026-09-08, Wi-Fi mode, dashboard open, renderer
 * off: 100 kB free when Play arrived, the full 20 kB ring granted, the station
 * playing cleanly -- and 13 kB free while it played, with a low-water mark of
 * 5.5 kB for the boot. At that level the dashboard's own WebServer could not
 * allocate a receive buffer ("fillBuffer(): Not enough memory", then "Invalid
 * request") and every page load fought the stream for the last block. Passing
 * the 70 kB start floor is not the same as having room to run.
 *
 * So the question asked here is not "can it start" but "what is left once it
 * has": the stream's own ~67 kB plus ~20 kB of pbufs and dashboard traffic
 * that arrive while it plays. Under this line the eight kilobytes the small
 * ring gives back are worth more as headroom than as buffer. A WROVER never
 * reaches this: its ring is in external RAM and the internal heap is untouched.
 */
const uint32_t STREAM_TIGHT_BELOW = 104000;

/*
 * What https costs on top, and why it usually does not fit.
 *
 * Measured on this board, for a 128 kbps MP3 stream:
 *
 *   ring + socket chunk + decode feed   23 kB   one allocation, this file
 *   libhelix MP3 state                 ~29 kB   eight allocations, its own
 *   helix frame + PCM buffers            7 kB
 *   HTTP, lwIP, socket                  ~8 kB
 *                                      ------
 *   plain http                         ~67 kB
 *   TLS record buffers + handshake     ~45 kB   mbedtls, 16 kB in + 16 kB out
 *                                      ------
 *   https                             ~112 kB
 *
 * A speaker with the dashboard up has about 108 kB free. The first column fits
 * with room to spare; the second does not fit at all, and what "does not fit"
 * looks like from inside mbedtls is an allocation failure that asserts rather
 * than returns -- so this is checked here, in advance, where it can be a
 * sentence instead of a panic.
 *
 * The 16 kB record buffers are an IDF sdkconfig option, not something the
 * application can shrink: the Arduino core arrives precompiled.
 */
const uint32_t STREAM_TLS_EXTRA = 45000;

/*
 * The autostart sentinel.
 *
 * A station that is set to resume at boot and crashes while connecting is a
 * speaker that never finishes booting, and the dashboard that could switch it
 * off is on the other side of the crash. So the attempt is written to flash
 * before it is made and cleared once the stream is playing; a boot that finds
 * the flag still set knows the last one did not survive, and disarms autostart
 * rather than trying again.
 *
 * This is the same shape as the radio-mode boot sentinel in management.cpp, and
 * for exactly the same reason: a setting the owner can change from a web page
 * must not be able to make the web page unreachable.
 */
const char *AUTOSTART_TRY_KEY = "autotry";

/// A stream that has delivered nothing for this long is dead, whatever the
/// socket believes. Icecast servers routinely leave a half-open connection
/// behind when they restart, and without this the speaker sits on it silently.
const uint32_t STALL_TIMEOUT_MS = 10000;

Preferences prefs;

SemaphoreHandle_t lock;
RadioStatus status;

/// What the task is being asked to do, as opposed to what it is doing. The two
/// are separate so that a request can be made from any task without waiting for
/// the current connection to notice.
struct Request {
  std::atomic<bool> changed;
  std::atomic<bool> play;
  int8_t station;
  bool cast;
  char url[RADIO_PLAY_URL_MAX];
  char name[RADIO_NAME_MAX];
};
Request request;

TaskHandle_t task;
std::atomic<bool> updatePaused{false};
std::atomic<bool> updateQuiescent{true};
bool running;
uint8_t volume127 = 90;
bool autostart;

/*
 * Deferred flash write for the volume.
 *
 * The alarm's fade-up and the sleep timer's fade-out both walk this value in
 * small steps, and writing each one to NVS would be tens of thousands of
 * erase cycles a year on one key for a level nobody chose. So a change marks
 * the setting dirty and net_radio_loop() writes it once the moving has
 * stopped -- the same arrangement management.cpp uses for the lighting
 * sliders, and for the same reason.
 */
bool volumeDirty;
uint32_t volumeDirtyAt;
const uint32_t VOLUME_PERSIST_QUIET_MS = 4000;

I2SStream *i2s;

/*
 * One allocation for all three working buffers.
 *
 * The ring, the socket chunk and the decoder feed have exactly the same
 * lifetime -- a stream -- so making them one block rather than three means one
 * malloc, one free, and no chance of leaving the heap with three
 * differently-sized holes in it after every station change.
 */
size_t arenaBytes = RING_BYTES_MIN + READ_CHUNK + DECODE_CHUNK;
uint8_t *arena;
/// True when the arena came out of external RAM, which changes what the
/// admission check below has to ask of the internal heap.
bool arenaInPsram;
uint8_t *ring;    // arena
uint8_t *chunk;   // arena + ringBytes
uint8_t *feed;    // arena + ringBytes + READ_CHUNK
size_t ringHead, ringTail, ringUsed;

/*
 * The ID3v2 tag in front of a file, and why it is dropped here.
 *
 * A station never starts with one; a file pushed by a UPnP controller nearly
 * always does, and the one that first got this far carried 237 kB of embedded
 * artwork in it. libhelix cannot decode a JPEG, so it scans it byte by byte
 * for a sync word, finding false ones and failing on each -- a burst of CPU
 * that produces no audio, during which the I2S write that is supposed to pace
 * this task never blocks (see the yield below for why that matters on a task
 * that shares a core with loop() at a higher priority). The tag says how long
 * it is in its own header, so the whole of it is skipped in one arithmetic
 * step instead, and the decoder meets the first real frame immediately.
 */
struct Id3Skip {
  bool checked;      ///< the first ten bytes have been looked at
  uint8_t head[10];  ///< those ten bytes, collected across reads if need be
  uint8_t headLen;
  uint32_t pending;  ///< tag bytes still to discard
};
Id3Skip id3;

/// The favourites. On the heap and not in .bss because 2.4 kB of DRAM that only
/// two of the three radio modes can ever use is 2.4 kB Bluedroid does not get
/// in the third.
RadioStation *stations;
uint8_t stationCount;

bool arenaAcquire(size_t ringWant) {
  heap_guard_mark("radio: sizing the jitter buffer");
  if (arena) return true;

  /*
   * Ask the board how big this is allowed to be, rather than deciding here.
   *
   * On a WROOM the answer is the internal heap minus its reserve, which lands
   * at the 20 kB this has always used. On a WROVER it is external RAM, and the
   * ring can be an order of magnitude deeper for free -- which is the entire
   * point of fitting the part, and was being wasted while this function called
   * plain malloc() and a fixed constant.
   */
  const size_t fixed = READ_CHUNK + DECODE_CHUNK;
  // The floor is the ring runStream() has decided this stream can afford. On a
  // board with no external RAM board_buffer_budget() grants exactly the floor
  // and nothing above it -- INTERNAL_RESERVE sees to that -- so this parameter
  // IS the ring there. On a WROVER the floor is never reached and the ring
  // comes out of external RAM at RING_BYTES_PSRAM, unchanged.
  const bool external = board_can(BOARD_CAP_PSRAM);
  const size_t floor = (external ? RING_BYTES_MIN : RING_BYTES_FLOOR) + fixed;
  size_t budget = external ? board_buffer_budget(RING_BYTES_PSRAM + fixed, floor)
                           : ringWant + fixed;
  if (!budget) return false;
  arena = (uint8_t *)board_alloc(budget, !external);
  if (!arena && budget > floor) {
    budget = floor;
    arena = (uint8_t *)board_alloc(budget, !external);
  }
  if (!arena) return false;
  arenaBytes = budget;

  arenaInPsram = board_ptr_in_psram(arena);
  ringBytes = arenaBytes - fixed;
  ring = arena;
  chunk = arena + ringBytes;
  feed = chunk + READ_CHUNK;
  LOGF("[radio] arena %u kB in %s, ring %u kB (~%u s at 128 kbps)\n",
       (unsigned)(arenaBytes / 1024), arenaInPsram ? "PSRAM" : "internal RAM",
       (unsigned)(ringBytes / 1024), (unsigned)(ringBytes / 16000));
  return true;
}

/*
 * Whether the heap can actually serve the decoder -- asked by taking the
 * memory and handing it straight back.
 *
 * See DECODER_RESERVE_MP3 above for why two thresholds could not answer this.
 * The short version: libhelix spins forever rather than returning an error, so
 * the only safe way to find out is to find out somewhere else first.
 *
 * And the library's own entry points will say. MP3InitDecoder() and
 * AACInitDecoder() make exactly the allocations CommonHelix::begin() is about
 * to make, in the same order and the same sizes, and both return null rather
 * than spinning when one of them cannot be had. The two buffers begin() then
 * resizes are public constants. So: take the decoder, take the buffers, free
 * all of it, and report. Fragmentation is included for free, because this is
 * not a model of the allocation -- it is the allocation.
 *
 * Fidelity of the answer: the probe frees in reverse order, so the same holes
 * are there for the real call a few microseconds later. This task is pinned to
 * core 1 above loop(), so nothing on that core can take them in between; only
 * the core-0 tasks (Wi-Fi, lwIP, the heap guard) can, and a stream that loses
 * that race now gets a refusal and a retry instead of a board that has to be
 * unplugged.
 *
 * Cost: a few hundred microseconds, once per stream.
 */
bool decoderMemoryFits(bool aac, uint32_t *costOut) {
  void *frame = nullptr;
  void *pcm = nullptr;
  bool ok = false;
  const uint32_t before = usableFree();
  uint32_t cost = 0;

  if (aac) {
    HAACDecoder h = AACInitDecoder();
    if (h) {
      frame = malloc(AAC_MAX_FRAME_SIZE);
      pcm = malloc(AAC_MAX_OUTPUT_SIZE);
      ok = frame && pcm;
      // While everything is still held, so this is what the decoder will
      // actually take rather than what the constants guess it takes.
      const uint32_t during = usableFree();
      cost = before > during ? before - during : 0;
      free(pcm);
      free(frame);
      AACFreeDecoder(h);
    }
  } else {
    HMP3Decoder h = MP3InitDecoder();
    if (h) {
      frame = malloc(MP3_MAX_FRAME_SIZE);
      pcm = malloc(MP3_MAX_OUTPUT_SIZE);
      ok = frame && pcm;
      const uint32_t during = usableFree();
      cost = before > during ? before - during : 0;
      free(pcm);
      free(frame);
      MP3FreeDecoder(h);
    }
  }
  if (costOut) *costOut = cost;
  return ok;
}

void arenaRelease() {
  board_free(arena);
  arena = nullptr;
  arenaInPsram = false;
  ringBytes = RING_BYTES_MIN;
  ring = chunk = feed = nullptr;
}

/// Set by the metadata callback, which the HTTP reader calls from inside
/// readBytes() -- so on the radio task, but at a point where taking the status
/// mutex would nest a lock inside the read path. Copied across at the top of
/// the next loop instead.
volatile bool metaDirty;
char metaTitle[RADIO_TEXT_MAX];
char metaName[RADIO_NAME_MAX];
char metaGenre[RADIO_TEXT_MAX];

void statusLock() {
  if (lock) xSemaphoreTake(lock, portMAX_DELAY);
}
void statusUnlock() {
  if (lock) xSemaphoreGive(lock);
}

void copyString(char *dest, size_t size, const char *src) {
  if (!dest || size == 0) return;
  if (!src) {
    dest[0] = 0;
    return;
  }
  snprintf(dest, size, "%s", src);
}

/*
 * Strips the control characters and trims a station's text.
 *
 * Stations send whatever their playout system had in a database field, which
 * includes tabs, stray CRs, and on a bad day a fragment of HTML. None of it
 * survives the OLED's font, and a control character in the middle of a JSON
 * string is a dashboard that fails to parse rather than a display glitch.
 */
void sanitize(char *text) {
  if (!text) return;
  char *out = text;
  for (char *in = text; *in; ++in) {
    const unsigned char c = (unsigned char)*in;
    if (c >= 0x20 || c == 0) *out++ = *in;
    else if (out != text && out[-1] != ' ') *out++ = ' ';
  }
  *out = 0;
  while (out > text && out[-1] == ' ') *--out = 0;
}

bool urlLooksPlayable(const char *url) {
  if (!url) return false;
  return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

bool urlIsSecure(const char *url) {
  return url && strncasecmp(url, "https://", 8) == 0;
}

/// The host part of a URL, for when a station sends no name of its own.
void hostFromUrl(const char *url, char *out, size_t size) {
  if (!out || size == 0) return;
  out[0] = 0;
  if (!url) return;
  const char *start = strstr(url, "://");
  start = start ? start + 3 : url;
  const char *at = strchr(start, '@');
  if (at) start = at + 1;
  size_t n = 0;
  while (start[n] && start[n] != '/' && start[n] != ':' && n + 1 < size) n++;
  memcpy(out, start, n);
  out[n] = 0;
}

// ------------------------------------------------------------- persistence --

void loadStations() {
  stationCount = 0;
  if (!prefs.begin("radio", false)) return;

  volume127 = (uint8_t)prefs.getUChar("vol", 90);
  if (volume127 > 127) volume127 = 127;
  volume127 = min(volume127, product_start_volume());
  autostart = prefs.getBool("auto", false);

  const size_t want = sizeof(RadioStation) * RADIO_MAX_STATIONS;
  // isKey() first: getBytesLength() on a key that has never been written logs
  // an error from inside Preferences, and a first boot is not an error.
  const size_t have = prefs.isKey("list") ? prefs.getBytesLength("list") : 0;
  if (have > 0 && have <= want) {
    prefs.getBytes("list", stations, have);
    stationCount = (uint8_t)prefs.getUChar("count", 0);
    if (stationCount > RADIO_MAX_STATIONS) stationCount = RADIO_MAX_STATIONS;
    // A blob written by a firmware with a different RADIO_MAX_STATIONS, or a
    // half-written one, must not be trusted past what it actually contains.
    const uint8_t fits = (uint8_t)(have / sizeof(RadioStation));
    if (stationCount > fits) stationCount = fits;
    for (uint8_t i = 0; i < stationCount; i++) {
      stations[i].name[RADIO_NAME_MAX - 1] = 0;
      stations[i].url[RADIO_URL_MAX - 1] = 0;
    }
  }

  if (stationCount == 0) {
    /*
     * A first boot with an empty list is a dashboard with nothing to press, and
     * "add a station" is a much harder first step than it looks -- finding a
     * working stream URL means knowing that the page you are looking at is not
     * one. So the list starts with four that are public, long-lived and
     * plain-HTTP MP3, chosen to span the range: two music, one talk, one
     * classical. They are ordinary favourites and can be edited or deleted like
     * any other.
     */
    struct Seed {
      const char *name;
      const char *url;
    };
    static const Seed seeds[] = {
        {"BBC Radio 6 Music",
         "http://stream.live.vc.bbcmedia.co.uk/bbc_6music"},
        {"FIP", "http://icecast.radiofrance.fr/fip-midfi.mp3"},
        {"SomaFM Groove Salad", "http://ice1.somafm.com/groovesalad-128-mp3"},
        {"Venice Classic Radio", "http://174.36.206.197:8000/stream"},
    };
    for (const Seed &seed : seeds) {
      copyString(stations[stationCount].name, RADIO_NAME_MAX, seed.name);
      copyString(stations[stationCount].url, RADIO_URL_MAX, seed.url);
      stationCount++;
    }
  }
}

void storeStations() {
  heap_guard_mark("radio: writing the station list");
  if (!prefs.isKey("vol") && stationCount == 0) return;
  prefs.putBytes("list", stations, sizeof(RadioStation) * stationCount);
  prefs.putUChar("count", stationCount);
}

// ------------------------------------------------------------------ output --

/*
 * Where decoded audio goes.
 *
 * Between the decoder and the DAC there are four jobs, and this is the only
 * place all four can be done at once:
 *
 *   mono to stereo    a good number of talk stations are mono, and the I2S
 *                     channel is not. Duplicating here rather than reopening
 *                     the channel keeps the DAC's clocks alone.
 *   the equaliser     the same five bands the Bluetooth path uses, so a curve
 *                     dialled in for one source is the curve for all of them.
 *   announcements     mixed in with the music ducked underneath, exactly as in
 *                     the A2DP path.
 *   volume            there is no AVRCP here to do it, so it is done in
 *                     software, before the soft knee inside the equaliser.
 *
 * Everything is int16 and in place, in a buffer the decoder owns. This runs on
 * the radio task and must not block for longer than the I2S write it ends with.
 */
class RadioOutput : public AudioOutput {
 public:
  size_t write(const uint8_t *data, size_t len) override {
    if (!i2s || !data || len < 4) return len;

    const size_t samples = len / sizeof(int16_t);
    int16_t *pcm = (int16_t *)data;

    if (channels == 1) {
      // Expanded into our own buffer: the decoder's is only as big as the mono
      // data, and writing past it would be a heap corruption that shows up
      // somewhere else entirely.
      size_t done = 0;
      while (done < samples) {
        const size_t take = min(samples - done, STEREO_FRAMES);
        for (size_t i = 0; i < take; i++) {
          stereo[2 * i] = pcm[done + i];
          stereo[2 * i + 1] = pcm[done + i];
        }
        emit(stereo, take);
        done += take;
      }
    } else {
      emit(pcm, samples / 2);
    }
    return len;
  }

  void setAudioInfo(AudioInfo info) override {
    AudioOutput::setAudioInfo(info);
    if (info.sample_rate == 0 || info.channels == 0) return;
    channels = info.channels;

    // The I2S channel is opened at 44.1 kHz in setup() and the stream may be at
    // any of the half-dozen rates a station might use. Retuning the channel
    // rather than resampling is both cheaper and better; it is safe here
    // because in the modes that have a radio nothing else is writing to it.
    AudioInfo out = info;
    out.channels = 2;
    if (out.sample_rate != lastRate) {
      lastRate = out.sample_rate;
      i2s->setAudioInfo(out);
      audio_eq_set_sample_rate(out.sample_rate);
      voice_set_sample_rate(out.sample_rate);
    }

    statusLock();
    status.sampleRate = info.sample_rate;
    status.channels = info.channels;
    statusUnlock();
  }

  void reset() {
    channels = 2;
    lastRate = 0;
    fadeIn();
  }
  void fadeIn() { fadeRemaining = fadeTotal = (lastRate ? lastRate : 44100) / 25; }
  void clearEmission() { emitted = false; }
  bool hasEmitted() const { return emitted; }

 private:
  /// Frames of the mono-to-stereo scratch buffer. Small on purpose: this is
  /// resident for the life of the firmware, and emit() loops over it anyway.
  static const size_t STEREO_FRAMES = 128;
  int16_t stereo[STEREO_FRAMES * 2];
  uint16_t channels = 2;
  uint32_t lastRate = 0;
  uint32_t fadeRemaining = 0, fadeTotal = 1;
  bool emitted = false;

  void emit(int16_t *frames, size_t count) {
    // Volume first, so the equaliser's soft knee is the last thing in the chain
    // and a boosted band cannot clip above a level the owner has already turned
    // down.
    if (volume127 < 127) {
      const int32_t gain = volume127;
      for (size_t i = 0; i < count * 2; i++) {
        frames[i] = (int16_t)(((int32_t)frames[i] * gain) >> 7);
      }
    }
    audio_eq_process(frames, count);
    product_dsp(frames, count);
    voice_mix(frames, count);
    for (size_t i = 0; i < count && fadeRemaining; ++i, --fadeRemaining) {
      const int32_t gain = fadeTotal - fadeRemaining;
      frames[2*i] = (int32_t)frames[2*i] * gain / fadeTotal;
      frames[2*i+1] = (int32_t)frames[2*i+1] * gain / fadeTotal;
    }
    audio_probe_feed((const Frame *)frames, (uint16_t)count);
    if (i2s->write((const uint8_t *)frames, count * 4)) emitted = true;
  }
};

RadioOutput output;

// --------------------------------------------------------------- ring buffer --

void ringClear() {
  ringHead = ringTail = ringUsed = 0;
}

size_t ringWrite(const uint8_t *data, size_t len) {
  time_shift_append(data, len);
  size_t written = 0;
  while (written < len && ringUsed < ringBytes) {
    const size_t space = ringBytes - ringUsed;
    size_t run = min(len - written, space);
    run = min(run, ringBytes - ringHead);
    memcpy(ring + ringHead, data + written, run);
    ringHead = (ringHead + run) % ringBytes;
    ringUsed += run;
    written += run;
  }
  return written;
}

/*
 * Puts one socket read into the ring, minus any ID3v2 tag at the very start.
 *
 * The header is ten bytes: "ID3", two version bytes, flags, and a 28-bit
 * synchsafe size that does not include the header itself (or the optional
 * ten-byte footer, flag 0x10). Anything that is not a tag goes straight
 * through, including the ten bytes that were held back to look at it.
 */
void ringWriteAudio(uint8_t *data, size_t len) {
  size_t off = 0;
  if (!id3.checked) {
    while (id3.headLen < sizeof(id3.head) && off < len) id3.head[id3.headLen++] = data[off++];
    if (id3.headLen < sizeof(id3.head)) return;  // still collecting the header
    id3.checked = true;
    const uint8_t *h = id3.head;
    const bool tag = h[0] == 'I' && h[1] == 'D' && h[2] == '3' && h[3] < 0xFF &&
                     h[4] < 0xFF && !(h[6] & 0x80) && !(h[7] & 0x80) &&
                     !(h[8] & 0x80) && !(h[9] & 0x80);
    if (tag) {
      uint32_t size = ((uint32_t)h[6] << 21) | ((uint32_t)h[7] << 14) |
                      ((uint32_t)h[8] << 7) | h[9];
      if (h[5] & 0x10) size += 10;  // footer present
      id3.pending = size;
      LOGF("[radio] skipping a %u kB ID3v2.%u tag ahead of the audio\n",
           (unsigned)((size + 10) / 1024), (unsigned)h[3]);
    } else {
      ringWrite(id3.head, sizeof(id3.head));  // not a tag: it is audio
    }
  }
  if (id3.pending) {
    const size_t drop = min((size_t)id3.pending, len - off);
    id3.pending -= (uint32_t)drop;
    off += drop;
  }
  if (off < len) ringWrite(data + off, len - off);
}

size_t ringRead(uint8_t *out, size_t len) {
  size_t taken = 0;
  while (taken < len && ringUsed > 0) {
    size_t run = min(len - taken, ringUsed);
    run = min(run, ringBytes - ringTail);
    memcpy(out + taken, ring + ringTail, run);
    ringTail = (ringTail + run) % ringBytes;
    ringUsed -= run;
    taken += run;
  }
  return taken;
}

// --------------------------------------------------------------- metadata --

/*
 * The ICY callback.
 *
 * Called from inside readBytes() on the radio task, so it does the least
 * possible: copy into a scratch buffer and set a flag. The status mutex is
 * taken by the loop that owns the read, not from underneath it.
 */
void onMetadata(MetaDataType type, const char *str, int len) {
  if (!str || len <= 0) return;
  char *dest = nullptr;
  size_t size = 0;
  switch (type) {
    case Title:
      dest = metaTitle;
      size = sizeof(metaTitle);
      break;
    case Name:
      dest = metaName;
      size = sizeof(metaName);
      break;
    case Genre:
      dest = metaGenre;
      size = sizeof(metaGenre);
      break;
    default:
      return;
  }
  const size_t n = min((size_t)len, size - 1);
  memcpy(dest, str, n);
  dest[n] = 0;
  sanitize(dest);
  metaDirty = true;
}

void adoptMetadata() {
  if (!metaDirty) return;
  metaDirty = false;
  statusLock();
  if (metaTitle[0]) {
    time_shift_metadata(metaTitle);
    if (!time_shift_active()) copyString(status.title, sizeof(status.title), metaTitle);
  }
  if (metaName[0]) copyString(status.name, sizeof(status.name), metaName);
  if (metaGenre[0]) copyString(status.genre, sizeof(status.genre), metaGenre);
  statusUnlock();
}

// ------------------------------------------------------------------- task --

void setState(RadioState state, const char *error = nullptr) {
  statusLock();
  if (status.state != state) status.stateSince = millis();
  status.state = state;
  if (error) copyString(status.error, sizeof(status.error), error);
  else if (state != RADIO_ERROR) status.error[0] = 0;
  statusUnlock();
  /*
   * The reason, on the serial log as well as in the status.
   *
   * Every failure between "opening" and "playing" used to be reported only to
   * whoever asked over the console or the dashboard. On the WROOM that meant
   * a renderer that opened the same URL every few seconds for minutes -- the
   * heap guard's census lines were the only sign anything was happening at all
   * -- while the one line that named the cause ("Not enough memory left for
   * the stream buffer") sat unread in status.error. Outside the lock, because
   * the UART is slow and the status mutex is taken from the decode path.
   */
  if (error && state == RADIO_ERROR) LOGF("[radio] error: %s\n", error);
}

/// Picks a decoder from what the server said it was sending, falling back to
/// the file extension and finally to MP3 -- which is what an Icecast server
/// that reports "application/octet-stream" is almost always serving.
/// Case-insensitive substring search. newlib has no strcasestr, and the two
/// needles here are short enough that the naive loop is the right answer.
bool containsCI(const char *haystack, const char *needle) {
  if (!haystack || !needle) return false;
  const size_t n = strlen(needle);
  for (const char *p = haystack; *p; ++p) {
    if (strncasecmp(p, needle, n) == 0) return true;
  }
  return false;
}

bool wantsAac(const char *contentType, const char *url) {
  if (contentType && (containsCI(contentType, "aac") || containsCI(contentType, "mp4a"))) {
    return true;
  }
  if (containsCI(contentType, "audio/mpeg") || containsCI(contentType, "audio/mp3"))
    return false;
  const char *query = strpbrk(url, "?#");
  const size_t len = query ? (size_t)(query - url) : strlen(url);
  return len >= 4 && strncasecmp(url + len - 4, ".aac", 4) == 0;
}

// AudioTools' URLStream deletes its internally owned clients before the
// HttpRequest member's destructor runs. Use caller-owned clients and bounded
// redirects so the request can safely shut down and TLS uses our verifier.
class RadioUrlStream : public URLStream {
 public:
  void configure(NetworkClient &plain, std::unique_ptr<NetworkClientSecure> &tls,
                 bool allowTls) {
    this->plain = &plain;
    this->tls = &tls;
    this->allowTls = allowTls;
  }

  bool begin(const char *uri, const char *accept = nullptr,
             MethodID action = GET, const char * = "",
             const char * = "") override {
    endClient = nullptr;
    char target[RADIO_PLAY_URL_MAX];
    copyString(target, sizeof(target), uri);
    request.setTimeout(CONNECT_TIMEOUT_MS);
    lastHttpCode = 0;
    for (unsigned redirects = 0; redirects <= 4 && !requestChanged(); redirects++) {
      const bool secure = urlIsSecure(target);
      // The upstream parser treats port 443 as TLS even with an http URL.
      // For this player the scheme alone chooses the transport.
      memcpy(target, secure ? "https://" : "http://", secure ? 8 : 7);
      url.setUrl(target);
      if (!url.host()[0] || url.port() <= 0 || url.port() > 65535) return false;
      NetworkClient *client = plain;
      if (secure) {
        if (!allowTls) return false;
        if (!*tls) {
          tls->reset(new (std::nothrow) NetworkClientSecure());
          if (!*tls) return false;
          if (product_verified_tls()) {
            extern const uint8_t bundleStart[] asm("_binary_x509_crt_bundle_start");
            extern const uint8_t bundleEnd[] asm("_binary_x509_crt_bundle_end");
            (*tls)->setCACertBundle(bundleStart, (size_t)(bundleEnd - bundleStart));
          } else {
            (*tls)->setInsecure();
          }
          (*tls)->setHandshakeTimeout(CONNECT_TIMEOUT_MS / 1000 + 1);
        }
        client = tls->get();
      }
      endClient = client;
      request.setClient(*client);
      if (!client->connect(url.host(), (uint16_t)url.port(), CONNECT_TIMEOUT_MS))
        return false;
      auto &headers = request.header();
      headers.setValues(action, url.path());
      char authority[RADIO_PLAY_URL_MAX];
      if (url.port() == (secure ? 443 : 80)) {
        copyString(authority, sizeof(authority), url.host());
      } else {
        snprintf(authority, sizeof(authority), "%s:%d", url.host(), url.port());
      }
      headers.put("Host", authority);
      headers.put("Connection", "close");
      headers.put("User-Agent", "esp32-blue-spk");
      headers.put("Accept-Encoding", "identity");
      headers.put("Accept", accept);
      headers.write(*client);
      // AudioTools' line reader treats a TCP gap as the end of a line and
      // can write outside its buffer after an oversized line. Read the
      // bounded response headers here, retaining only fields playback uses.
      if (!readHeaders()) return false;
      const int code = lastHttpCode;
      if (code == 200 || code == 206) {
        chunked = request.reply().isChunked();
        content_length = chunked ? 0 : request.contentLength();
        total_read = 0;
        active = true;
        return true;
      }
      const char *location = request.getReplyHeader("Location");
      if (code < 300 || code >= 400 || !location || !*location) return false;
      int length;
      if (urlLooksPlayable(location)) {
        length = snprintf(target, sizeof(target), "%s", location);
      } else if (location[0] == '/' && location[1] == '/') {
        length = snprintf(target, sizeof(target), "%s:%s", url.protocol(), location);
      } else if (location[0] == '/') {
        length = snprintf(target, sizeof(target), "%s%s", url.urlRoot(), location);
      } else if (!strstr(location, "://")) {
        const char *path = url.path();
        const char *query = strpbrk(path, "?#");
        size_t dir = query ? (size_t)(query - path) : strlen(path);
        while (dir && path[dir - 1] != '/') dir--;
        length = snprintf(target, sizeof(target), "%s%.*s%s",
                          url.urlRoot(), (int)dir, path, location);
      } else {
        return false;
      }
      if (length < 0 || (size_t)length >= sizeof(target)) return false;
      // Keep the verification policy on the entire redirect chain.
      if (secure && !urlIsSecure(target)) return false;
      client->stop();
      request.reply().clear();
    }
    return false;
  }

  operator bool() override { return active; }

  int available() override {
    if (!active) return 0;
    if (!chunked) return endClient->available();
    // At most one line (including extensions) per call, preserving a split
    // delimiter without waiting for a future TCP segment.
    for (size_t i = 0; i < 130 && chunk.needsFraming() && endClient->available(); i++) {
      const int c = endClient->read();
      if (c < 0) break;
      chunk.delimiter((char)c);
    }
    const int ready = endClient->available();
    return ready > 0 ? (int)min((size_t)ready, chunk.remaining()) : 0;
  }

  size_t readBytes(uint8_t *buffer, size_t len) override {
    const int ready = available();
    if (ready <= 0) return 0;
    if (content_length > 0) {
      const size_t left = total_read < content_length ? content_length - total_read : 0;
      len = min(len, left);
    }
    if (!len) return 0;
    const int n = endClient->read(buffer, min((size_t)ready, len));
    if (n <= 0) return 0;
    if (chunked) chunk.consume(n);
    total_read += n;
    return n;
  }

  bool bodyComplete() const { return chunked && chunk.finished(); }
  bool framingError() const { return chunked && chunk.failed(); }
  int httpCode() const { return lastHttpCode; }

  bool peerClosed() {
    if (!endClient || endClient->available() > 0) return false;
    if (endClient != plain) return !endClient->connected();
    if (plain->fd() < 0) return true;
    char byte;
    const int n = recv(plain->fd(), &byte, 1, MSG_DONTWAIT | MSG_PEEK);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
  }

 private:
  bool readHeaders() {
    constexpr size_t MAX_HEADER_BYTES = 8192;
    char line[512];
    size_t used = 0;
    size_t bytes = 0;
    bool overflow = false;
    bool statusLine = true;
    const uint32_t started = millis();
    auto &reply = request.reply();
    reply.clear();
    while (bytes < MAX_HEADER_BYTES && !requestChanged() &&
           (uint32_t)(millis() - started) < CONNECT_TIMEOUT_MS) {
      const int c = endClient->read();
      if (c < 0) {
        if (peerClosed()) return false;
        vTaskDelay(1);
        continue;
      }
      bytes++;
      if (c == '\0') return false;
      if (c != '\n') {
        if (used < sizeof(line) - 1) line[used++] = (char)c;
        else overflow = true;
        continue;
      }
      if (used && line[used - 1] == '\r') used--;
      line[used] = '\0';
      used = 0;
      if (statusLine) {
        if (overflow || (strncmp(line, "HTTP/1.", 7) != 0 &&
                         strncmp(line, "ICY ", 4) != 0)) return false;
        const char *code = strchr(line, ' ');
        if (!code) return false;
        char *end;
        lastHttpCode = strtol(code + 1, &end, 10);
        if (lastHttpCode < 100 || lastHttpCode > 599 ||
            (*end && *end != ' ')) return false;
        statusLine = false;
      } else if (!line[0]) {
        if (lastHttpCode < 200 && lastHttpCode != 101) {
          statusLine = true;
          reply.clear();
          continue;
        }
        return true;
      } else {
        char *value = strchr(line, ':');
        if (!value) return false;
        *value++ = '\0';
        while (*value == ' ' || *value == '\t') value++;
        char *end = value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
        if (strcasecmp(line, "Transfer-Encoding") == 0) {
          if (overflow || strcasecmp(value, "chunked") != 0) return false;
          reply.put("Transfer-Encoding", "chunked");
        } else if (strcasecmp(line, "Content-Length") == 0) {
          const long length = strtol(value, &end, 10);
          if (overflow || end == value || *end || length < 0 || length == LONG_MAX)
            return false;
          reply.put("Content-Length", value);
        } else if (strcasecmp(line, "Location") == 0) {
          if (overflow) return false;
          reply.put("Location", value);
        } else if (!overflow && (strcasecmp(line, "Content-Type") == 0 ||
                   strcasecmp(line, "icy-metaint") == 0 ||
                   strcasecmp(line, "icy-br") == 0 ||
                   strcasecmp(line, "icy-name") == 0 ||
                   strcasecmp(line, "icy-description") == 0 ||
                   strcasecmp(line, "icy-genre") == 0 ||
                   strcasecmp(line, "icy-url") == 0)) {
          reply.put(line, value);
        }
      }
      overflow = false;
    }
    return false;
  }

  static bool requestChanged() { return ::request.changed.load(); }
  NetworkClient *plain = nullptr;
  std::unique_ptr<NetworkClientSecure> *tls = nullptr;
  NetworkClient *endClient = nullptr;
  bool allowTls = false;
  bool chunked = false;
  int lastHttpCode = 0;
  HttpChunk chunk;
};

class RadioIcyStream : public ICYStreamT<RadioUrlStream> {
 public:
  RadioIcyStream(NetworkClient &plain, std::unique_ptr<NetworkClientSecure> &tls,
                 bool allowTls) : ICYStreamT<RadioUrlStream>(READ_CHUNK) {
    url.configure(plain, tls, allowTls);
  }
  bool peerClosed() { return url.peerClosed(); }
  bool bodyComplete() const { return url.bodyComplete(); }
  bool framingError() const { return url.framingError(); }
  int httpCode() const { return url.httpCode(); }
};

/*
 * One connection, from the socket opening to the stream ending.
 *
 * Returns when the stream stops for any reason. `stopped` distinguishes "the
 * owner pressed stop", which must not reconnect, from every other ending, which
 * must.
 */
void runStream(const char *url, bool cast, bool *stopped, bool *terminal) {
  *stopped = false;

  /*
   * Not while the updater holds TLS. This is a wait, not a failure -- the
   * caller's backoff brings us back in a couple of seconds, and by then the
   * check has finished and given its forty kilobytes back.
   */
  if (management_update_busy()) {
    setState(RADIO_RECONNECTING, "Waiting for the update check to finish");
    LOGLN("[radio] deferring: the firmware update check has the network");
    vTaskDelay(pdMS_TO_TICKS(2000));
    return;
  }

  /*
   * Refuse before allocating anything, rather than dying inside the HTTP
   * client. The message carries the actual numbers because "not enough memory"
   * on its own tells nobody what to do about it.
   *
   * The figures below are INTERNAL heap, and that distinction is the whole of
   * this block's history. ESP.getFreeHeap() is
   * heap_caps_get_free_size(MALLOC_CAP_INTERNAL) -- it does not count external
   * RAM at all. So on a WROVER with four usable megabytes of PSRAM this check
   * was reading ~150 kB, refusing the stream, and reporting "Low memory" at
   * somebody looking at a board with 8 MB fitted. It was right about the
   * number and wrong about the question.
   *
   * Internal heap is still the right thing to ask about, because what actually
   * needs it cannot live anywhere else: the socket, the TLS session, and the
   * decoder task's stack. What does NOT need it is the jitter buffer, which is
   * most of STREAM_HEAP_FLOOR and which arenaAcquire() now puts in external RAM
   * when there is any. So the requirement drops by exactly that much when the
   * arena is going elsewhere.
   */
  const bool secure = urlIsSecure(url);
  const bool arenaElsewhere = board_can(BOARD_CAP_PSRAM);
  const uint32_t arenaInternal =
      arenaElsewhere ? 0u : (uint32_t)(RING_BYTES_MIN + READ_CHUNK + DECODE_CHUNK);
  const uint32_t floorNow =
      STREAM_HEAP_FLOOR - (uint32_t)(RING_BYTES_MIN + READ_CHUNK + DECODE_CHUNK) +
      arenaInternal;
  const uint32_t needed = floorNow + (secure ? STREAM_TLS_EXTRA : 0);
  const uint32_t heap = usableFree();
  const uint32_t block = usableLargest();

  /*
   * Admit the stream on the small ring, on a board whose arena is internal,
   * whenever the heap at this moment says the full one would leave too little
   * to run on -- see STREAM_TIGHT_BELOW for the measurement behind the line.
   * The saving is the difference between the two rings, and it comes off
   * `needed` because the floor was built from the full ring; so this also
   * rescues a start that the full ring alone would have had refused. Never on
   * a WROVER, whose ring is in external RAM and costs the internal heap
   * nothing.
   *
   * What this no longer does is CHOOSE the ring. That happens after the
   * handshake, out of what the handshake actually left, and it can land lower
   * than RING_BYTES_TIGHT -- so this is the ring the admission arithmetic
   * assumes, and it is deliberately the pessimistic one of the two.
   */
  const uint32_t tightSaving =
      arenaElsewhere ? 0u : (uint32_t)(RING_BYTES_MIN - RING_BYTES_TIGHT);
  const bool tight = !arenaElsewhere && heap < STREAM_TIGHT_BELOW;
  const uint32_t neededNow = tight ? needed - tightSaving : needed;
  if (tight) {
    LOGF("[radio] %u B free: admitting this on the small ring so the dashboard "
         "keeps room to answer while it plays\n", (unsigned)heap);
  }
  // The block floor exists for the arena, so it only applies while the arena is
  // coming out of the internal heap. A TLS context wants large pieces too, and
  // STREAM_TLS_EXTRA above is what accounts for those. With the small ring the
  // arena is a smaller block, and the floor follows it.
  const uint32_t blockFloor =
      arenaElsewhere ? 12000u
                     : (tight ? (uint32_t)(RING_BYTES_FLOOR + READ_CHUNK + DECODE_CHUNK + 1024)
                              : STREAM_BLOCK_FLOOR);
  if (heap < neededNow || block < blockFloor) {
    char why[RADIO_TEXT_MAX];
    if (secure && heap >= floorNow) {
      // It would have fitted without the encryption, which makes the fix a
      // one-character edit to the address rather than a lost cause.
      snprintf(why, sizeof(why), "Not enough memory for https - try http://");
    } else if (arenaElsewhere) {
      // Say "internal", because the owner can see the PSRAM figure elsewhere on
      // the same page and "low memory" next to "4 MB free" reads as a bug.
      snprintf(why, sizeof(why), "Low internal RAM: %u free, %u block",
               (unsigned)heap, (unsigned)block);
    } else {
      snprintf(why, sizeof(why), "Low memory: %u free, %u block", (unsigned)heap,
               (unsigned)block);
    }
    setState(RADIO_ERROR, why);
    LOGF("[radio] refusing to start a %s stream: %u B free, %u B largest block "
         "(needs %u / %u)\n", secure ? "https" : "http", (unsigned)heap,
         (unsigned)block, (unsigned)neededNow, (unsigned)blockFloor);
    if (secure && heap >= floorNow) {
      LOGLN("[radio] the same station over plain http would fit. TLS needs "
            "another ~45 kB for its record buffers, and this chip does not "
            "have it while the dashboard is up.");
    }
    return;
  }

  NetworkClient plain;
  std::unique_ptr<NetworkClientSecure> tls;
  const bool allowTls = secure ||
      (heap >= neededNow + STREAM_TLS_EXTRA && block >= STREAM_BLOCK_FLOOR);
  // The clients outlive both the stream and its internal HTTP request.
  std::unique_ptr<RadioIcyStream> stream(
      new (std::nothrow) RadioIcyStream(plain, tls, allowTls));
  if (!stream) {
    setState(RADIO_ERROR, "Out of memory opening the stream");
    return;
  }
  metaTitle[0] = metaName[0] = metaGenre[0] = 0;
  metaDirty = false;
  stream->setMetadataCallback(onMetadata);
  // The pinned library constructs its header vector via initializer_list.
  // Resize before it writes the request. The response reader uses its own
  // bounded line buffer, so the unused library buffer can stay empty.
  stream->httpRequest().header().resize(HTTP_MAX_LEN);
  if (cast) stream->addRequestHeader("transferMode.dlna.org", "Streaming");

  setState(RADIO_CONNECTING);
  /*
   * The whole address and its length, before the HTTP client sees it.
   *
   * Not decoration. A stream that fails inside the client library gives a
   * backtrace through the library and says nothing about what it was asked to
   * fetch, and the two things worth knowing at that point are the exact URL and
   * whether anything shortened it on the way in.
   */
  heap_guard_mark("radio: opening the stream");
  char host[RADIO_NAME_MAX];
  hostFromUrl(url, host, sizeof(host));
  LOGF("[radio] opening media on %s (%u URI bytes)\n", host, (unsigned)strlen(url));
  const uint32_t startedAt = millis();
  const bool opened = stream->begin(url, "audio/mpeg, audio/aac, */*;q=0.1");
  while (opened && !request.changed && stream->available() == 0 &&
         !stream->peerClosed() && !stream->bodyComplete() && !stream->framingError() &&
         (uint32_t)(millis() - startedAt) < CONNECT_TIMEOUT_MS) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (request.changed) return;
  if (!opened || stream->available() <= 0) {
    const int code = stream->httpCode();
    if (!opened && code >= 300) {
      char why[RADIO_TEXT_MAX];
      snprintf(why, sizeof(why), "Media server returned HTTP %d", code);
      *terminal = cast && code >= 400 && code < 500 && code != 408 && code != 429;
      setState(RADIO_ERROR, why);
    } else {
      setState(RADIO_ERROR, opened ? "The media server sent no audio" :
                                     "Could not open the media URL");
    }
    return;
  }

  stream->httpRequest().setTimeout(250);
  const char *contentType = stream->getReplyHeader("content-type");
  const char *query = strpbrk(url, "?#");
  size_t pathLength = query ? (size_t)(query - url) : strlen(url);
  if (containsCI(contentType, "mp4") || containsCI(contentType, "m4a") ||
      containsCI(contentType, "flac") || containsCI(contentType, "wav") ||
      containsCI(contentType, "opus") ||
      (pathLength >= 4 && strncasecmp(url + pathLength - 4, ".m4a", 4) == 0)) {
    *terminal = cast;
    setState(RADIO_ERROR, "Unsupported media format: use MP3 or ADTS AAC");
    return;
  }
  const char *bitrateText = stream->getReplyHeader("icy-br");

  statusLock();
  status.bitrate = bitrateText ? (uint32_t)atoi(bitrateText) : 0;
  status.underruns = 0;
  status.bytes = 0;
  status.sampleRate = 0;
  status.channels = 0;
  const bool aac = wantsAac(contentType, url);
  copyString(status.codec, sizeof(status.codec), aac ? "AAC" : "MP3");
  statusUnlock();

  /*
   * The working buffers, claimed only now.
   *
   * After the handshake rather than before it: an https connection's peak heap
   * use is during the certificate walk, and holding 22 kB across that is the
   * difference between a station that plays and one that reports being out of
   * memory. The socket has not been read from yet, so nothing is lost by
   * waiting.
   */
  /*
   * How big the ring may be, decided from what the handshake actually left
   * rather than from a constant chosen before it.
   *
   * The old arrangement picked between two fixed rings from the heap figure at
   * Play, a good deal of allocation earlier, and it could not see the one thing
   * that matters on a WROOM: the decoder still has to fit AFTER this. With the
   * dashboard and the UPnP renderer up, the 12 kB "tight" ring left 40,800
   * bytes and libhelix wanted more -- and losing that argument is a board that
   * has to be unplugged, not a stream that does not play.
   *
   * So the ring takes what is left over instead of taking a share: reserve what
   * the decoder will want (DECODER_RESERVE_*, by codec, because AAC's state and
   * its 8 kB PCM buffer are half as much again) plus what has to survive it
   * (STREAM_WORKING_RESERVE), and the ring is whatever remains -- bounded by
   * the ring this firmware has always used at the top and by RING_BYTES_FLOOR
   * at the bottom. Below the floor it does not shrink further: it starts anyway
   * and lets decoderMemoryFits() give the honest answer a few lines down.
   *
   * A WROVER skips all of it. Its ring is in external RAM and costs the
   * internal heap nothing, so it asks for RING_BYTES_MIN as the floor exactly
   * as before and board_buffer_budget() hands it the PSRAM-sized one.
   */
  // The renderer no longer holds six working buffers across a control pass.
  // Keep a separate floor for its WROOM workload, above the measured lwIP
  // failure below 11 kB and with room for the dashboard and a SOAP body.
  const uint32_t workingReserve = cast && !arenaElsewhere ? 18 * 1024 : STREAM_WORKING_RESERVE;
  size_t ringWant = RING_BYTES_MIN;
  if (!arenaElsewhere) {
    const uint32_t reserve =
        (aac ? DECODER_RESERVE_AAC : DECODER_RESERVE_MP3) + workingReserve;
    const uint32_t fixed = (uint32_t)(READ_CHUNK + DECODE_CHUNK);
    const uint32_t freeNow = usableFree();
    const uint32_t spare = freeNow > reserve + fixed ? freeNow - reserve - fixed : 0;
    const uint32_t largest = usableLargest();
    const uint32_t contiguous = largest > fixed + 1024 ? largest - fixed - 1024 : 0;
    ringWant = min(RING_BYTES_MIN, (size_t)min(spare, contiguous));
    if (ringWant < RING_BYTES_FLOOR) ringWant = RING_BYTES_FLOOR;
    LOGF("[radio] ring %u kB: %u B usable, keeping %u back for the %s decoder "
         "and what has to run beside it\n",
         (unsigned)(ringWant / 1024), (unsigned)freeNow, (unsigned)reserve,
         aac ? "AAC" : "MP3");
  }

  if (!arenaAcquire(ringWant)) {
    setState(RADIO_ERROR, "Not enough memory left for the stream buffer");
    return;
  }

  /*
   * The decoder's memory, taken and given back before libhelix is allowed to
   * want it. See decoderMemoryFits(): the library's allocator spins forever
   * rather than failing, on this task, at a priority that takes loop() down
   * with it. A refusal here is a sentence in status.error and a retry on the
   * backoff; a refusal there is a board that needs its EN button pressed.
   */
  heap_guard_mark("radio: probing the decoder's memory");
  const uint32_t freeBeforeCodec = usableFree();
  uint32_t decoderCost = 0;
  const bool fits = decoderMemoryFits(aac, &decoderCost);
  if (request.changed) { arenaRelease(); return; }

  /*
   * Fitting is necessary and it is not sufficient.
   *
   * A stream that gets the decoder in by spending the last of the heap plays
   * for a few seconds and then takes the board down -- not in this file, and
   * not with a message anybody can use. The soak on 2026-09-13 ended with
   * "after the codec: 10736 free, 5108 block" followed by an abort() on core 1
   * inside the network stack, which is the failure mode STREAM_HEAP_FLOOR was
   * written for and could not see, because it is asked before the connection
   * rather than after it.
   *
   * So the second question is asked here, with the one number that is not a
   * guess: what the probe actually spent. Everything downstream of this point
   * -- the dashboard's receive buffers, lwIP's pbufs, the renderer's working
   * regions -- has to come out of what is left, and STREAM_WORKING_RESERVE is
   * how much of it there has to be.
   */
  const bool roomAfter =
      freeBeforeCodec >= decoderCost + workingReserve;

  if (!fits || !roomAfter) {
    const uint32_t blockNow = usableLargest();
    arenaRelease();
    char why[RADIO_TEXT_MAX];
    if (!fits) {
      snprintf(why, sizeof(why),
               "Not enough memory for the %s decoder: %u free, %u block",
               aac ? "AAC" : "MP3", (unsigned)freeBeforeCodec,
               (unsigned)blockNow);
    } else {
      snprintf(why, sizeof(why),
               "The %s decoder fits but leaves nothing to run on: %u free, it "
               "wants %u", aac ? "AAC" : "MP3", (unsigned)freeBeforeCodec,
               (unsigned)decoderCost);
    }
    setState(RADIO_ERROR, why);
    LOGF("[radio] not starting the %s decoder: %u B free, %u B largest block, "
         "it costs %u B and %u B has to survive it. Nothing was handed to "
         "libhelix, so the board is still answering.\n",
         aac ? "AAC" : "MP3", (unsigned)freeBeforeCodec, (unsigned)blockNow,
         (unsigned)decoderCost, (unsigned)workingReserve);
    return;
  }

  heap_guard_mark("radio: building the codec object");

  // Built here and destroyed at the end of the stream, so the ~30 kB the codec
  // needs is only held while something is playing. In a mode where the web
  // server may be asked to do TLS at any moment, that is not a small thing.
  AudioDecoder *codec = aac ? (AudioDecoder *)new (std::nothrow) AACDecoderHelix()
                            : (AudioDecoder *)new (std::nothrow) MP3DecoderHelix();
  EncodedAudioStream *decoder =
      codec ? new (std::nothrow) EncodedAudioStream(&output, codec) : nullptr;
  if (!decoder) {
    delete codec;
    arenaRelease();
    setState(RADIO_ERROR, "Not enough memory left to start the decoder");
    return;
  }
  output.reset();
  heap_guard_mark("radio: decoder->begin(), where libhelix allocates");
  decoder->begin();
  // AudioTools' wrapper returns true even when the Helix driver failed.
  // The driver's active flag is the authoritative result after allocation.
  if (!static_cast<bool>(*codec)) {
    decoder->end(); delete decoder; delete codec;
    arenaRelease();
    setState(RADIO_ERROR, "Decoder allocation failed; memory was safely released");
    return;
  }
  heap_guard_mark("radio: decoder allocated");
  LOGF("[radio] %s decoder in (%u B); %u B usable heap left, %u B largest\n",
       aac ? "AAC" : "MP3", (unsigned)decoderCost, (unsigned)usableFree(),
       (unsigned)usableLargest());

  const int contentLength = stream->contentLength();
  const bool chunked = stream->httpRequest().reply().isChunked();
  const bool live = !cast || bitrateText ||
                    stream->getReplyHeader("icy-metaint");
  time_shift_begin(live && !aac && contentLength <= 0, status.bitrate);
  id3 = Id3Skip{};
  ringClear();
  setState(RADIO_BUFFERING);
  adoptMetadata();

  const size_t prebuffer = prebufferBytes();
  bool decoding = false;
  bool played = false;
  uint32_t decodeStartedAt = 0;
  bool finished = false;  ///< the media ended, as opposed to the connection
  uint32_t lastByteAt = millis();
  uint32_t lastPercentAt = 0;

  heap_guard_mark("radio: playing");
  while (true) {
    // A new request, or a stop, outranks everything.
    if (request.changed) break;
    if (WiFi.status() != WL_CONNECTED) {
      setState(RADIO_ERROR, "Wi-Fi went away");
      break;
    }

    if (time_shift_active()) {
      ringTail = ringHead; ringUsed = 0; // History owns playback; keep receiving.
      if (time_shift_service()) {
        output.fadeIn(); decoder->end(); decoder->begin();
        if (!static_cast<bool>(*codec)) { setState(RADIO_ERROR, "Not enough memory to restart decoder"); break; }
      }
    }
    // Fill.
    const size_t space = ringBytes - ringUsed;
    // The streaming reader reports only payload currently ready on the socket.
    const int available = stream->available();
    if (space && available > 0) {
      const size_t want = min(min(space, READ_CHUNK), (size_t)available);
      const size_t before = stream->totalRead();
      const size_t got = stream->readBytes(chunk, want);
      // An ICY read can consume a metadata block without returning audio.
      if (stream->totalRead() != before) lastByteAt = millis();
      if (got > 0) {
        ringWriteAudio(chunk, got);
        statusLock();
        status.bytes += got;
        statusUnlock();
      }
    }

    adoptMetadata();
    const size_t buffered = time_shift_active() ? time_shift_available() : ringUsed;
    if (time_shift_active()) {
      const char *title = time_shift_title();
      statusLock(); copyString(status.title, sizeof(status.title), title); statusUnlock();
    }

    /*
     * A file ends; a station does not.
     *
     * A pushed track arrives with a Content-Length, and when that many bytes
     * have been read there is nothing more coming -- which is not an error, not
     * a reason to reconnect, and certainly not a reason to fetch the whole song
     * again from the top, which is what the reconnect path would do. Once the
     * ring has been played out the stream is finished and the transport goes
     * idle, which is what tells a controller to send the next track. A live
     * stream has no Content-Length and none of this applies to it.
     */
    const bool closed = available <= 0 && stream->peerClosed();
    const bool eof = contentLength > 0 ?
        stream->totalRead() >= (size_t)contentLength :
        !live && ((closed && !chunked) || stream->bodyComplete());
    if (eof && buffered == 0) {
      if (!played) {
        *terminal = cast;
        setState(RADIO_ERROR, "The requested media produced no audio");
        break;
      }
      LOGF("[radio] end of media after %u bytes\n", (unsigned)stream->totalRead());
      finished = true;
      break;
    }
    if (stream->framingError()) {
      setState(RADIO_ERROR, "Invalid HTTP chunk framing from the media server");
      break;
    }
    if (!eof && (closed || stream->bodyComplete())) {
      setState(RADIO_ERROR, "The media server closed the connection");
      break;
    }
    // Not while the tail of a finished file is still playing out of the ring:
    // nothing is meant to be arriving then.
    if (!eof && (uint32_t)(millis() - lastByteAt) > STALL_TIMEOUT_MS) {
      setState(RADIO_ERROR, "The stream stopped sending");
      break;
    }

    // Report the buffer level about ten times a second. More often than that is
    // a mutex taken in the middle of the decode path for a number nobody can
    // read that fast.
    const uint32_t now = millis();
    if (now - lastPercentAt >= 100) {
      lastPercentAt = now;
      statusLock();
      status.bufferPercent = (uint8_t)min((size_t)100, buffered * 100 / ringBytes);
      statusUnlock();
    }

    if (time_shift_paused()) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
    if (!decoding) {
      if (buffered < prebuffer && !eof) {
        // Nothing to do but wait for the socket. Yielding here rather than
        // spinning is what keeps the Wi-Fi task fed while the buffer fills.
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      decoding = true;
      output.clearEmission();
      decodeStartedAt = millis();
    }

    if (buffered == 0) {
      // The buffer ran dry with the stream still open: the connection cannot
      // keep up. Go back to filling rather than feeding the decoder silence,
      // which is what makes the difference audible as a pause rather than as a
      // burst of noise.
      statusLock();
      status.underruns++;
      statusUnlock();
      decoding = false;
      setState(RADIO_BUFFERING);
      continue;
    }

    const size_t take = time_shift_active() ? time_shift_read(feed, DECODE_CHUNK) : ringRead(feed, DECODE_CHUNK);
    /*
     * This blocks inside the I2S write, which is what paces the whole loop --
     * when the decoder produces audio. When it does not (bytes it cannot sync
     * to, a codec that does not match the container) the write returns at
     * once, and a task pinned to loop()'s core at a higher priority that never
     * blocks is a task that has switched the console, the dashboard and the
     * renderer off. So a write that came back without waiting is followed by
     * the shortest possible yield. In normal playback each write waits tens of
     * milliseconds on the DMA queue and this costs nothing at all.
     */
    const uint32_t wroteAt = millis();
    decoder->write(feed, take);
    if (decodeStartedAt && output.hasEmitted()) {
      decodeStartedAt = 0;
      setState(RADIO_PLAYING);
      if (!played) {
        played = true;
        statusLock();
        status.playingSince = millis();
        statusUnlock();
        if (prefs.isKey(AUTOSTART_TRY_KEY)) prefs.remove(AUTOSTART_TRY_KEY);
        voice_say(VOICE_RADIO_PLAYING, VOICE_CAT_RADIO);
      }
    } else if (decodeStartedAt && (uint32_t)(millis() - decodeStartedAt) > STALL_TIMEOUT_MS) {
      *terminal = cast;
      setState(RADIO_ERROR, "The decoder received data but produced no audio");
      break;
    }
    if ((uint32_t)(millis() - wroteAt) < 2) vTaskDelay(1);
  }

  /*
   * Order matters, and so does the second delete.
   *
   * EncodedAudioStream holds the decoder as a raw pointer and does not own it:
   * its end() releases libhelix's frame and PCM buffers, but nothing ever frees
   * the wrapper. Deleting the stream first and the codec second is the only
   * arrangement in which the buffers are released before the object that owns
   * them goes away, and it is the difference between a speaker that reconnects
   * for a week and one that runs out of heap overnight.
   */
  time_shift_end();
  decoder->end();
  delete decoder;
  delete codec;
  // Everything this stream held goes back before the next attempt, so a station
  // that is retrying on a backoff is not sitting on 22 kB while it waits.
  arenaRelease();

  /*
   * A finished file is a stop. Clearing the play request is what keeps the
   * task from opening the same URL again on its next pass; it is left alone if
   * a new request has landed in the meantime, because that one wins.
   */
  statusLock();
  if (finished && !request.changed) request.play = false;
  *stopped = finished || (request.changed && !request.play);
  statusUnlock();
}

void radioTask(void *) {
  uint32_t backoff = RECONNECT_MIN_MS;
  // The task's own copy of what it was last asked to play. Sized for the
  // pushed case, because that is what arrives in request.url.
  char url[RADIO_PLAY_URL_MAX] = {0};
  char primaryUrl[RADIO_PLAY_URL_MAX] = {0};
  bool cast = false;

  for (;;) {
    if (updatePaused.load()) {
      statusLock();
      request.play = false;
      request.changed = false;
      statusUnlock();
      setState(RADIO_IDLE);
      updateQuiescent.store(true);
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    // Pick up whatever was last asked for.
    if (request.changed) {
      statusLock();
      request.changed = false;
      if (request.play) {
        status.station = request.station;
        cast = request.cast;
        copyString(status.url, sizeof(status.url), request.url);
        copyString(status.name, sizeof(status.name), request.name);
        copyString(url, sizeof(url), request.url);
        copyString(primaryUrl, sizeof(primaryUrl), url);
        status.title[0] = 0;
        status.genre[0] = 0;
        status.reconnects = 0;
        status.bufferPercent = 0;
      }
      const int station = status.station;
      statusUnlock();
      backoff = RECONNECT_MIN_MS;
      if (request.play) product_event("station-primary", station);
      if (!request.play) setState(RADIO_IDLE);
    }

    if (!request.play || !url[0]) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (WiFi.status() != WL_CONNECTED) {
      setState(RADIO_RECONNECTING, "Waiting for Wi-Fi");
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    voice_say(VOICE_RADIO_CONNECTING, VOICE_CAT_RADIO);
    bool stopped = false;
    bool terminal = false;
    runStream(url, cast, &stopped, &terminal);
    if (terminal) {
      statusLock();
      if (!request.changed) request.play = false;
      statusUnlock();
      continue;
    }

    if (stopped || !request.play || request.changed) {
      if (!request.changed) setState(RADIO_IDLE);
      continue;
    }

    // The stream ended by itself. Announce the first failure only: a station
    // that has been down for an hour should not be saying so every minute.
    if (status.reconnects == 0) voice_say(VOICE_RADIO_FAILED, VOICE_CAT_RADIO);
    statusLock();
    status.reconnects++;
    const uint32_t failures = status.reconnects;
    const int station = status.station;
    statusUnlock();
    if (station >= 0 && failures >= 2) {
      char backup[192]; product_station_alternative(station, backup, sizeof(backup));
      if (backup[0]) {
        copyString(url, sizeof(url), failures % 2 == 0 ? backup : primaryUrl);
        product_event(failures % 2 == 0 ? "station-alternative" : "station-primary", station);
      }
    }
    // Keep the last failure visible in the dashboard while backing off.
    statusLock();
    if (!request.changed) status.state = RADIO_RECONNECTING;
    statusUnlock();

    const uint32_t waitUntil = millis() + backoff;
    while ((int32_t)(waitUntil - millis()) > 0 && !request.changed) {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    backoff = min(backoff * 2, RECONNECT_MAX_MS);
  }
}

/*
 * Brings the decoder task up, if it is not already.
 *
 * Created on the first station rather than at boot, for the same reason the
 * buffers are: a task's stack comes out of the heap, and ten kilobytes held
 * from boot on a speaker nobody has asked to play anything is ten kilobytes the
 * updater's TLS handshake does not have. Once created it stays -- tearing a
 * task down and standing it up again around every stop is a race for a saving
 * that no longer matters once the arena is gone.
 */
bool ensureTask() {
  if (task) return true;
  /*
   * 10 kB. The deepest thing that happens on this task by a wide margin is the
   * TLS handshake for an https station, which walks a certificate chain against
   * the Mozilla root bundle; libhelix keeps its frame buffers on the heap, so
   * the decoder itself is shallow.
   */
  const BaseType_t ok =
      xTaskCreatePinnedToCore(radioTask, "radio", 10240, nullptr, 2, &task, 1);
  if (ok != pdPASS) {
    task = nullptr;
    LOGLN("[radio] not enough memory to start the decoder task");
    copyString(status.error, sizeof(status.error),
               "Not enough memory to start the decoder");
    status.state = RADIO_ERROR;
    return false;
  }
  return true;
}

/// Publish the whole request before the decoder task can consume it.
bool requestPlay(bool play, int8_t station, const char *url, const char *name,
                 bool cast = false) {
  statusLock();
  if (play && (updatePaused.load() || management_update_busy() || !ensureTask())) {
    statusUnlock();
    return false;
  }
  if (!play && cast && !request.cast) {
    statusUnlock();
    return false;
  }
  if (play && df_player_running() && !df_player_pause()) {
    statusUnlock();
    return false;
  }
  request.play = play;
  if (play) {
    request.station = station;
    request.cast = cast;
    copyString(request.url, sizeof(request.url), url);
    copyString(request.name, sizeof(request.name), name);
    status.state = RADIO_CONNECTING;
    status.stateSince = millis();
    status.error[0] = '\0';
  }
  request.changed = true;
  statusUnlock();
  return true;
}

}  // namespace

bool net_radio_begin(void *out) {
  if (running) return true;
  i2s = (I2SStream *)out;
  if (!i2s) return false;

  lock = xSemaphoreCreateMutex();
  if (!lock) return false;

  stations = (RadioStation *)board_alloc(RADIO_MAX_STATIONS * sizeof(RadioStation), true);
  if (!stations) {
    LOGLN("[radio] no room for the station list; internet radio is off "
                   "this boot");
    vSemaphoreDelete(lock);
    lock = nullptr;
    return false;
  }
  memset(stations, 0, RADIO_MAX_STATIONS * sizeof(RadioStation));
  ringClear();

  memset(&status, 0, sizeof(status));
  status.state = RADIO_IDLE;
  status.station = -1;
  loadStations();

  /*
   * No task and no buffers yet.
   *
   * Everything the radio needs to run -- a 10 kB task stack and a 22 kB arena --
   * is claimed on the first station and given back when the stream ends. A
   * speaker that is never asked to play one pays for the station list and
   * nothing else, which is what keeps the firmware updater's TLS handshake
   * possible. See ensureTask() and arenaAcquire().
   *
   * The task, when it is created, goes on core 1 alongside the Arduino loop and
   * deliberately not on core 0: core 0 runs the Wi-Fi and lwIP tasks and the UI
   * render task, and putting a decoder that wants a steady share of a core on
   * top of the stack that is feeding it is how a stream that is fine on the
   * bench underruns on a busy network. Priority 2 puts it above loop() and
   * below the network stack, which is the order the audio actually needs.
   */
  running = true;
  /*
   * The buffer is sized when a stream starts, not now -- board_buffer_budget()
   * asks what is actually allocatable at that moment. Printing arenaBytes here
   * reported the floor, which on a board with external RAM was off by a factor
   * of twenty. Say what the policy is instead; arenaAcquire() logs the number.
   */
  LOGF("[radio] ready, %u stations, buffer %u-%u kB, sized when a stream starts\n",
                (unsigned)stationCount,
                (unsigned)((RING_BYTES_MIN + READ_CHUNK + DECODE_CHUNK) / 1024),
                (unsigned)((RING_BYTES_PSRAM + READ_CHUNK + DECODE_CHUNK) / 1024));

  /*
   * Did the last boot survive its own autostart?
   *
   * If the flag is still set, it did not: the speaker crashed somewhere between
   * asking for a station and hearing one. Disarm rather than repeat, because
   * repeating is a boot loop and a boot loop has no dashboard.
   */
  if (autostart && prefs.getBool(AUTOSTART_TRY_KEY, false)) {
    LOGLN("[radio] the last boot did not survive starting a station; autostart "
          "is now off. Turn it back on from the Radio page once you know why.");
    prefs.remove(AUTOSTART_TRY_KEY);
    autostart = false;
    prefs.putBool("auto", false);
  }

  // Nothing is started here. Autostart is serviced from net_radio_loop() once
  // the network has settled -- see there for why booting straight into a
  // stream is the worst possible moment to ask for 50 kB.
  return true;
}

// Called by the control task; acknowledgement comes from the radio task only
// after runStream has destroyed the decoder, TLS session, arena and history.
void net_radio_update_pause(bool pause) {
  if (pause) {
    updateQuiescent.store(!task);
    updatePaused.store(true);
    net_radio_stop();
  } else {
    updatePaused.store(false);
  }
}
bool net_radio_update_ready() { return updateQuiescent.load(); }

bool net_radio_running() { return running; }

RadioState net_radio_cast_state(const char *uri) {
  statusLock();
  const bool selected = request.cast && (!uri || strcmp(uri, request.url) == 0);
  const RadioState state = selected && (request.play || status.state == RADIO_ERROR)
      ? status.state : RADIO_IDLE;
  statusUnlock();
  return state;
}

static RadioState net_radio_state() {
  statusLock();
  const RadioState state = status.state;
  statusUnlock();
  return state;
}

bool net_radio_active() {
  if (!running) return false;
  const RadioState state = net_radio_state();
  return state == RADIO_PLAYING || state == RADIO_BUFFERING;
}

bool net_radio_owns_dac() {
  if (!running) return false;
  // The request is what the task acts on next; the state is what it is doing
  // now. Either one means the channel is spoken for.
  return request.play || net_radio_active();
}

void net_radio_snapshot(RadioStatus *out) {
  if (!out) return;
  if (!running) {
    memset(out, 0, sizeof(*out));
    out->station = -1;
    return;
  }
  statusLock();
  *out = status;
  statusUnlock();
}

/*
 * Publishes into player_state.h so the OLED can draw a radio the same way it
 * draws a phone. Arduino loop task only -- player_state is a single-writer
 * seqlock, and in the modes that have a radio this is the writer.
 */
void net_radio_loop() {
  if (!running) return;

  /*
   * Autostart, once the speaker has settled.
   *
   * Not from net_radio_begin(): at that point the station is still associating,
   * DHCP has not finished, mDNS and the web server have not started, and the
   * Wi-Fi driver is at its peak allocation. Asking for a socket, a 22 kB arena
   * and a 30 kB decoder in the middle of that is asking for the one failure
   * this chip handles worst -- an allocation that fails inside the IDF, which
   * asserts rather than returning an error.
   *
   * Twelve seconds after the station has an address, everything above has
   * finished and given its temporary memory back.
   */
  static bool autostartDone;
  static uint32_t onlineSince;
  // A controller or dashboard may already have selected the first stream
  // while Wi-Fi was settling. That request wins over the boot preset.
  if (request.play) autostartDone = true;
  if (!autostartDone && autostart && stationCount > 0 && !management_update_busy()) {
    if (WiFi.status() != WL_CONNECTED) {
      onlineSince = 0;
    } else {
      if (!onlineSince) onlineSince = millis() | 1;
      if ((uint32_t)(millis() - onlineSince) > 12000) {
        autostartDone = true;
        // Written before the attempt, cleared when a stream actually plays.
        prefs.putBool(AUTOSTART_TRY_KEY, true);
        LOGLN("[radio] resuming the last station");
        net_radio_play_station(0);
      }
    }
  }

  if (volumeDirty && (uint32_t)(millis() - volumeDirtyAt) >= VOLUME_PERSIST_QUIET_MS) {
    volumeDirty = false;
    prefs.putUChar("vol", volume127);
  }

  RadioStatus s;
  net_radio_snapshot(&s);

  static RadioState lastState = RADIO_IDLE;
  static bool lastPaused;
  static uint32_t lastTitleHash;
  static bool wasOwner;

  const bool live = s.state == RADIO_PLAYING || s.state == RADIO_BUFFERING;
  const bool ownsDac = request.play || live;
  if (ownsDac && !wasOwner) ps_set_source(PS_SRC_RADIO);
  if (wasOwner && !ownsDac && df_player_running()) ps_set_source(PS_SRC_DFPLAYER);
  wasOwner = ownsDac;
  if (!ownsDac && df_player_running()) {
    lastState = RADIO_IDLE;
    lastTitleHash = 0;
    return;
  }
  const bool paused = time_shift_paused();
  if (s.state != lastState || paused != lastPaused) {
    lastState = s.state;
    lastPaused = paused;
    ps_set_source_connection(live || s.state == RADIO_CONNECTING, s.name);
    ps_set_streaming(s.state == RADIO_PLAYING && !paused);
    ps_set_playback(paused ? PS_PAUSED : s.state == RADIO_PLAYING ? PS_PLAYING : PS_STOPPED);
  }

  if (live) {
    // A stream has no track list and no length, so the fields that would carry
    // them are used for what a station does supply: the station in the artist
    // line, the genre in the album line, and the now-playing text as the title.
    uint32_t hash = 5381;
    for (const char *p = s.title; *p; ++p) hash = hash * 33 + (uint8_t)*p;
    if (hash != lastTitleHash) {
      lastTitleHash = hash;
      ps_new_track();
      ps_set_track_text(s.title[0] ? s.title : s.name, s.name, s.genre);
    }
    if (s.sampleRate) ps_set_sample_rate((uint16_t)s.sampleRate);
  }
  ps_set_volume(volume127);
}

bool net_radio_play_station(uint8_t index) {
  if (!running || index >= stationCount || management_update_busy()) return false;
  return requestPlay(true, (int8_t)index, stations[index].url, stations[index].name);
}

bool net_radio_play_url(const char *url, const char *name, bool cast) {
  if (management_update_busy()) return false;
  if (!running || !urlLooksPlayable(url)) return false;
  /*
   * Refused, not truncated.
   *
   * snprintf() into request.url would have made this fit by cutting the tail
   * off, and the result is a well-formed request for a resource that does not
   * exist -- or, worse, a URL whose structure the parser no longer recognises.
   * Either way the failure surfaces a long way from the cause. A caller that
   * gets false here can say something useful instead.
   */
  if (strlen(url) >= RADIO_PLAY_URL_MAX) {
    LOGF("[radio] refusing a %u-character address; the limit is %u\n",
         (unsigned)strlen(url), (unsigned)(RADIO_PLAY_URL_MAX - 1));
    return false;
  }
  char fallback[RADIO_NAME_MAX];
  if (!name || !name[0]) {
    hostFromUrl(url, fallback, sizeof(fallback));
    name = fallback;
  }
  return requestPlay(true, -1, url, name, cast);
}

void net_radio_stop() {
  if (!running) return;
  requestPlay(false, -1, nullptr, nullptr);
}

void net_radio_stop_cast() {
  if (running) requestPlay(false, -1, nullptr, nullptr, true);
}

bool net_radio_toggle() {
  if (management_update_busy()) return false;
  if (!running) return false;
  if (net_radio_owns_dac()) {
    net_radio_stop();
    return true;
  }
  RadioStatus previous;
  net_radio_snapshot(&previous);
  if (previous.url[0])
    return requestPlay(true, previous.station, previous.url, previous.name);
  return net_radio_play_station(0);
}

bool net_radio_step_station(bool forward) {
  if (!running || stationCount < 2) return false;
  int8_t current = status.station;
  if (current < 0) current = 0;
  const int8_t next = (int8_t)((current + (forward ? 1 : stationCount - 1)) % stationCount);
  return net_radio_play_station((uint8_t)next);
}

void net_radio_set_volume(uint8_t volume) {
  const uint8_t want = product_volume_limit(volume > 127 ? 127 : volume);
  if (want == volume127) return;
  volume127 = want;
  volumeDirty = true;
  volumeDirtyAt = millis();
}

uint8_t net_radio_volume() { return volume127; }

bool net_radio_autostart() { return autostart; }

void net_radio_set_autostart(bool on) {
  if (autostart == on) return;
  autostart = on;
  if (running) prefs.putBool("auto", on);
}

uint8_t net_radio_station_count() { return stationCount; }

bool net_radio_station(uint8_t index, RadioStation *out) {
  if (!out || index >= stationCount) return false;
  *out = stations[index];
  return true;
}

bool net_radio_set_station(uint8_t index, const char *name, const char *url) {
  if (!urlLooksPlayable(url)) return false;
  if (index >= stationCount) {
    if (stationCount >= RADIO_MAX_STATIONS) return false;
    index = stationCount++;
  }
  copyString(stations[index].url, RADIO_URL_MAX, url);
  if (name && name[0]) {
    copyString(stations[index].name, RADIO_NAME_MAX, name);
  } else {
    hostFromUrl(url, stations[index].name, RADIO_NAME_MAX);
  }
  sanitize(stations[index].name);
  return true;
}

bool net_radio_remove_station(uint8_t index) {
  if (index >= stationCount) return false;
  if (running && status.station == (int8_t)index && net_radio_active()) {
    net_radio_stop();
  }
  for (uint8_t i = index; i + 1 < stationCount; i++) stations[i] = stations[i + 1];
  stationCount--;
  memset(&stations[stationCount], 0, sizeof(RadioStation));
  // The playing index refers to a list that just shifted underneath it.
  if (running) {
    statusLock();
    if (status.station == (int8_t)index) status.station = -1;
    else if (status.station > (int8_t)index) status.station--;
    statusUnlock();
  }
  return true;
}

bool net_radio_move_station(uint8_t index, bool up) {
  if (index >= stationCount) return false;
  const uint8_t other = up ? (uint8_t)(index - 1) : (uint8_t)(index + 1);
  if (up ? index == 0 : other >= stationCount) return false;
  const RadioStation tmp = stations[index];
  stations[index] = stations[other];
  stations[other] = tmp;
  if (running) {
    statusLock();
    if (status.station == (int8_t)index) status.station = (int8_t)other;
    else if (status.station == (int8_t)other) status.station = (int8_t)index;
    statusUnlock();
  }
  return true;
}

void net_radio_store_stations() {
  if (!running) return;
  storeStations();
}

const char *net_radio_state_name(RadioState state) {
  switch (state) {
    case RADIO_IDLE: return "idle";
    case RADIO_CONNECTING: return "connecting";
    case RADIO_BUFFERING: return "buffering";
    case RADIO_PLAYING: return "playing";
    case RADIO_RECONNECTING: return "reconnecting";
    case RADIO_ERROR: return "error";
  }
  return "unknown";
}

bool net_radio_screen_wanted() {
  if (!running) return false;
  RadioStatus s;
  net_radio_snapshot(&s);
  switch (s.state) {
    case RADIO_PLAYING:
    case RADIO_BUFFERING:
    case RADIO_CONNECTING:
    case RADIO_RECONNECTING:
      return true;
    case RADIO_ERROR:
      // A failure is worth showing, but not forever: after a minute the clock
      // is more use than an error nobody is standing there reading.
      return s.error[0] && (uint32_t)(millis() - s.stateSince) < 60000;
    default:
      return false;
  }
}

const char *net_radio_screen_line() {
  static char line[RADIO_TEXT_MAX + RADIO_NAME_MAX];
  RadioStatus s;
  net_radio_snapshot(&s);
  switch (s.state) {
    case RADIO_CONNECTING:
      snprintf(line, sizeof(line), "Connecting to %s", s.name[0] ? s.name : "the station");
      break;
    case RADIO_BUFFERING:
      snprintf(line, sizeof(line), "Buffering %u%%", (unsigned)s.bufferPercent);
      break;
    case RADIO_RECONNECTING:
      snprintf(line, sizeof(line), "Reconnecting to %s", s.name[0] ? s.name : "the station");
      break;
    case RADIO_ERROR:
      snprintf(line, sizeof(line), "%s", s.error[0] ? s.error : "Stream stopped");
      break;
    case RADIO_PLAYING:
      snprintf(line, sizeof(line), "%s", s.title[0] ? s.title : s.name);
      break;
    default:
      snprintf(line, sizeof(line), "%s",
               stationCount ? "Pick a station on the dashboard"
                            : "Add a station on the dashboard");
      break;
  }
  return line;
}

bool net_radio_command(const char *line) {
  if (!line || strncmp(line, "station", 7) != 0) return false;
  const char *rest = line + 7;
  while (*rest == ' ') rest++;

  if (!running) {
    LOGLN("[radio] internet radio is not running in this mode");
    return true;
  }

  if (*rest == 0 || strcmp(rest, "list") == 0) {
    RadioStatus s;
    net_radio_snapshot(&s);
    LOGF("[radio] %s", net_radio_state_name(s.state));
    if (s.name[0]) LOGF(" | %s", s.name);
    if (s.title[0]) LOGF(" | %s", s.title);
    if (s.bitrate) LOGF(" | %u kbps", (unsigned)s.bitrate);
    if (s.sampleRate) {
      LOGF(" | %s %u Hz %s", s.codec, (unsigned)s.sampleRate,
                    s.channels == 1 ? "mono" : "stereo");
    }
    LOGF(" | buffer %u%%", (unsigned)s.bufferPercent);
    if (s.underruns) LOGF(" | %u underruns", (unsigned)s.underruns);
    if (s.error[0]) LOGF(" | %s", s.error);
    LOGF(" | volume %u", (unsigned)volume127);
    /*
     * The two ways this feature can go wrong on a chip this size, as numbers.
     *
     * An https handshake is by a wide margin the deepest thing that runs on the
     * decoder task, so a stack margin down to a few hundred bytes is a crash
     * waiting for a longer certificate chain. And "arena" is the 22 kB a stream
     * holds while it plays -- if that says "held" with nothing playing, it has
     * leaked, and the heap figures next to it are what the firmware updater's
     * TLS handshake has to work with.
     */
    if (task) {
      LOGF(" | task stack %u B free",
                    (unsigned)(uxTaskGetStackHighWaterMark(task) * sizeof(StackType_t)));
    } else {
      LOGP(" | task not started");
    }
    LOGF(" | arena %s | heap %u free, %u largest\n",
                  arena ? "held" : "released", (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());
    for (uint8_t i = 0; i < stationCount; i++) {
      LOGF("  %u%c %-28s %s\n", (unsigned)(i + 1),
                    s.station == (int8_t)i ? '*' : '.', stations[i].name,
                    stations[i].url);
    }
    if (!stationCount) LOGLN("  (no stations stored)");
    return true;
  }
  if (strcmp(rest, "stop") == 0) {
    net_radio_stop();
    LOGLN("[radio] stopped");
    return true;
  }
  if (strcmp(rest, "next") == 0 || strcmp(rest, "prev") == 0) {
    if (!net_radio_step_station(rest[0] == 'n')) {
      LOGLN("[radio] fewer than two stations stored");
    }
    return true;
  }
  const int index = atoi(rest);
  if (index >= 1 && index <= stationCount) {
    net_radio_play_station((uint8_t)(index - 1));
    LOGF("[radio] playing %s\n", stations[index - 1].name);
    return true;
  }
  if (urlLooksPlayable(rest)) {
    net_radio_play_url(rest, nullptr);
    LOGF("[radio] playing %s\n", rest);
    return true;
  }
  LOGLN("[radio] usage: station | station <n> | station <url> | "
                 "station stop|next|prev");
  return true;
}

#endif  // CAP_NET_RADIO
