// Music: what is playing in craftikMusic (which also reports Spotify). Feeds three LED modes
// (cover colours, 2x2 cover art, visualiser) and the music card on the lamp's web page.
//
//   GET <base>/api/lamp/now                       song, progress, 4 cover colours (every 4 s)
//   GET <base>/api/lamp/art?format=jpg&size=176   the cover for the web page       (page open)
//   GET <base>/api/lamp/levels?from=..&seconds=30 5 bands at about 10 fps          (Visualiser)
//
// All need the header X-Lamp-Key. The API is read-only.
//
// Threading: musicService() runs on the network task (never on the animation loop). It publishes
// into `music` and the asset buffers under musicLock; the loop reads copies.
//
// The key is a secret: it is stored in the lamp's flash (set from the web page), only ever sent
// in the request header, and never printed, logged or returned by any API. The browser never
// needs it: the lamp downloads the cover and serves it itself.
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <memory>
#include <new>

#define MUSIC_DEFAULT_URL "https://eco.craftik.bd/music"
#define MUSIC_OLD_DEFAULT_URL "http://192.168.0.199:4180"   // earlier builds; replaced on load

// Root CA bundle (Mozilla's list) that ships inside the ESP-IDF mbedTLS library. The server's
// chain is checked against these roots and its hostname is verified; no leaf is pinned.
// This toolchain is built without MBEDTLS_HAVE_TIME_DATE, so expiry dates are NOT checked.
extern const uint8_t musicCaBundle[] asm("_binary_x509_crt_bundle_start");

enum MusicState : uint8_t {
  MUSIC_CONNECTING,    // just switched on / settings changed
  MUSIC_PLAYING,
  MUSIC_PAUSED,
  MUSIC_NOTHING,       // server says nothing to show
  MUSIC_BADKEY,        // 401, or no key saved yet
  MUSIC_BLOCKED,       // 429: too many bad keys, waiting
  MUSIC_UNREACHABLE,   // several polls in a row failed (network, timeout, 502, certificate ...)
  MUSIC_NOTAPI         // the address answers, but not with the lamp API (404 / HTML / odd JSON)
};
enum LevelState : uint8_t { LEVELS_WAITING, LEVELS_READY, LEVELS_NONE };

constexpr uint32_t MUSIC_POLL_MS        = 4000;    // normal polling
constexpr uint32_t MUSIC_BADKEY_MS      = 60000;   // after 401: slow retries
constexpr uint32_t MUSIC_BLOCKED_MS     = 65000;   // after 429: wait at least 60 s
constexpr uint32_t MUSIC_BACKOFF_MAX_MS = 30000;   // other failures: 4, 8, 16, 30 s
constexpr uint8_t  MUSIC_FAILS_BEFORE_IDLE = 3;    // one failed request changes nothing
constexpr uint32_t MUSIC_HTTP_TIMEOUT_MS = 10000;
constexpr uint32_t MUSIC_ART_TIMEOUT_MS  = 15000;   // the server may need over 10 s for a cover
constexpr uint32_t MUSIC_CARD_HOLD_MS   = 15000;   // keep polling this long after the page last asked
constexpr size_t   MUSIC_JPG_MAX        = 32768;
constexpr int      MUSIC_BANDS          = 5;
constexpr int      MUSIC_LEVEL_SECONDS  = 30;      // fetched per chunk
constexpr int      MUSIC_LEVEL_FRAMES   = 600;     // buffer: 30 s at up to 20 fps
constexpr int32_t  MUSIC_LEVEL_AHEAD_MS = 10000;   // fetch the next chunk when less than this is left

struct MusicInfo {
  MusicState state = MUSIC_CONNECTING;
  bool hasColors = false;
  uint8_t col[4][3] = {};
  LevelState levels = LEVELS_WAITING;
  bool artReady = false;       // JPEG for the web page is cached
  char id[72] = "";
  char title[336] = "";        // 80 characters of UTF-8 (e.g. Bangla) fit
  char artist[336] = "";
  char source[16] = "";
  uint32_t progressMs = 0, durationMs = 0, progressAt = 0;
  int lastCode = 0;            // last HTTP status (negative = connection error)
  uint32_t polls = 0, fails = 0, songChanges = 0;
  uint32_t nextPollAt = 0;
  uint32_t connects = 0, lastMs = 0;   // new connections opened; duration of the last request
  uint32_t stackFree = 0;      // network task: least stack ever left, bytes
};

MusicInfo music;
SemaphoreHandle_t musicLock = nullptr;
char musicUrl[128] = MUSIC_DEFAULT_URL;
char musicKey[128] = "";
volatile bool musicActive = false;        // set by the network task: polling is wanted at all
volatile bool musicWantLevels = false;    // Visualiser is showing
volatile uint32_t musicCardSeen = 0;      // millis() when the open web page last asked (0 = never)
volatile bool musicSettingsChanged = false;

static std::shared_ptr<uint8_t> musicJpg; // cover for the web page (under musicLock)
static size_t musicJpgLen = 0;
static char musicJpgId[72] = "";

static uint8_t musicLvl[MUSIC_LEVEL_FRAMES * MUSIC_BANDS];   // current chunk (under musicLock)
static char musicLvlId[72] = "";
static uint32_t musicLvlFrom = 0;
static int musicLvlCount = 0, musicLvlFps = 10;
static bool musicLvlEnd = false;          // the chunk reaches the end of the song

inline void musicInit() { musicLock = xSemaphoreCreateMutex(); }

inline void musicSnapshot(MusicInfo& out) {
  xSemaphoreTake(musicLock, portMAX_DELAY);
  out = music;
  xSemaphoreGive(musicLock);
}

// Where the song is right now, from the last progress_ms.
inline uint32_t musicPosition(const MusicInfo& m, uint32_t now) {
  uint32_t p = m.progressMs;
  if (m.state == MUSIC_PLAYING) p += min<uint32_t>(now - m.progressAt, 20000);   // don't run on if polls stop
  return m.durationMs && p > m.durationMs ? m.durationMs : p;
}

// The 5 band levels (0..1) at a position, blended between frames. False if not buffered.
inline bool musicLevelsAt(const char* id, uint32_t posMs, float* out) {
  bool ok = false;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  if (musicLvlCount > 0 && posMs >= musicLvlFrom && strcmp(id, musicLvlId) == 0) {
    float f = (posMs - musicLvlFrom) * musicLvlFps / 1000.0f;
    int a = (int)f;
    if (a < musicLvlCount) {
      int b = min(a + 1, musicLvlCount - 1);
      float u = f - a;
      for (int k = 0; k < MUSIC_BANDS; k++)
        out[k] = (musicLvl[a * MUSIC_BANDS + k] * (1 - u) + musicLvl[b * MUSIC_BANDS + k] * u) / 255.0f;
      ok = true;
    }
  }
  xSemaphoreGive(musicLock);
  return ok;
}

// The cached cover, if it belongs to `id`. The shared pointer keeps it alive while it is sent.
inline std::shared_ptr<uint8_t> musicArt(const String& id, size_t& len) {
  std::shared_ptr<uint8_t> p;
  len = 0;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  if (musicJpg && id == musicJpgId) { p = musicJpg; len = musicJpgLen; }
  xSemaphoreGive(musicLock);
  return p;
}

inline void musicSetConfig(const String& url, const String& key, bool setKey) {
  xSemaphoreTake(musicLock, portMAX_DELAY);
  if (url.length()) strlcpy(musicUrl, url.c_str(), sizeof musicUrl);
  if (setKey) strlcpy(musicKey, key.c_str(), sizeof musicKey);
  xSemaphoreGive(musicLock);
  musicSettingsChanged = true;
}

// https:// anywhere, or plain http:// only to a private IPv4 address (a server on the home
// network, or a test mock), so the key never crosses the internet unencrypted.
inline bool musicUrlAllowed(const String& url) {
  bool https = url.startsWith("https://");
  if (!https && !url.startsWith("http://")) return false;
  int from = https ? 8 : 7, slash = url.indexOf('/', from);
  String host = url.substring(from, slash < 0 ? url.length() : slash);
  if (!host.length() || host.indexOf('@') >= 0) return false;
  if (https) return true;
  int colon = host.indexOf(':');
  if (colon >= 0) host.remove(colon);
  IPAddress ip;
  for (char c : host) if (!isdigit((unsigned char)c) && c != '.') return false;
  if (!ip.fromString(host)) return false;
  return ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) || (ip[0] == 192 && ip[1] == 168);
}

// scheme://host[:port] - who would receive the key
inline String musicOrigin(const String& url) {
  int slash = url.indexOf('/', url.indexOf("//") + 2);
  return slash < 0 ? url : url.substring(0, slash);
}

inline const char* musicStateName(MusicState s) {
  static const char* const N[] = {"connecting", "playing", "paused", "nothing", "badkey",
                                  "blocked", "unreachable", "notapi"};
  return N[s];
}
inline const char* levelStateName(LevelState s) {
  static const char* const N[] = {"waiting", "ready", "none"};
  return N[s];
}

// ---------- connection (network task only) ----------
// Kept open between requests, so the TLS handshake happens only when needed. The HTTPClient
// holds a pointer to the client, so the two are always created and destroyed TOGETHER.
static HTTPClient* musicHttp = nullptr;
static WiFiClient* musicConn = nullptr;

static void musicDisconnect() {
  delete musicHttp; musicHttp = nullptr;   // first: it still points at the client
  delete musicConn; musicConn = nullptr;   // closes the socket and frees the TLS buffers
}

// Collects a reply body into a fixed buffer (binary safe, also for chunked replies).
class MusicSink : public Stream {
 public:
  MusicSink(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap) {}
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* p, size_t n) override {
    if (n > cap_ - len) { overflow = true; n = cap_ - len; }
    memcpy(buf_ + len, p, n);
    len += n;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
  size_t len = 0;
  bool overflow = false;
 private:
  uint8_t* buf_;
  size_t cap_;
};

struct MusicReply {
  int code = -1;               // HTTP status, negative = no usable reply
  size_t len = 0;
  String trackId;
  int fps = 0;
  long fromMs = -1;
};

// GET <base><path>. The reply body goes into buf.
static MusicReply musicGet(const char* path, uint8_t* buf, size_t cap) {
  MusicReply r;
  char url[224], key[128];
  xSemaphoreTake(musicLock, portMAX_DELAY);
  snprintf(url, sizeof url, "%s%s", musicUrl, path);
  strlcpy(key, musicKey, sizeof key);
  xSemaphoreGive(musicLock);

  bool opened = false;
  uint32_t started = millis();
  if (WiFi.status() != WL_CONNECTED) musicDisconnect();
  else {
    if (!musicConn) {
      if (strncmp(url, "https://", 8) == 0) {
        WiFiClientSecure* tls = new WiFiClientSecure();
        tls->setCACertBundle(musicCaBundle);           // verify the server; never setInsecure()
        tls->setHandshakeTimeout(MUSIC_HTTP_TIMEOUT_MS / 1000);
        musicConn = tls;
      } else musicConn = new WiFiClient();
      musicHttp = new HTTPClient();
      static const char* WANT[] = {"X-Track-Id", "X-Fps", "X-From-Ms"};
      musicHttp->collectHeaders(WANT, 3);
    }
    opened = !musicConn->connected();
    bool keep = false;
    if (musicHttp->begin(*musicConn, url)) {           // redirects are not followed (default): the key stays put
      musicHttp->setConnectTimeout(MUSIC_HTTP_TIMEOUT_MS);   // after begin(): they use the client
      musicHttp->setTimeout(strstr(path, "/art") ? MUSIC_ART_TIMEOUT_MS : MUSIC_HTTP_TIMEOUT_MS);
      if (key[0]) musicHttp->addHeader("X-Lamp-Key", key);
      r.code = musicHttp->GET();
      if (r.code > 0) {
        r.trackId = musicHttp->header("X-Track-Id");
        r.fps = musicHttp->header("X-Fps").toInt();
        if (musicHttp->header("X-From-Ms").length()) r.fromMs = musicHttp->header("X-From-Ms").toInt();
        // The whole reply must be read, or the connection can't be used again.
        int size = musicHttp->getSize();
        if (size <= (int)cap) {
          MusicSink sink(buf, cap);
          int got = size == 0 ? 0 : musicHttp->writeToStream(&sink);
          if (got >= 0 && !sink.overflow) { r.len = sink.len; keep = true; }
          else if (r.code == 200) r.code = -100;        // cut off: treat as a failed request
        }
      }
      musicHttp->end();
    }
    if (!keep) musicDisconnect();
  }
  uint32_t took = millis() - started;

  xSemaphoreTake(musicLock, portMAX_DELAY);
  if (opened) music.connects++;
  music.lastMs = took;
  music.stackFree = uxTaskGetStackHighWaterMark(nullptr);
  xSemaphoreGive(musicLock);
  return r;
}

// ---------- scheduling state (network task only) ----------
static uint32_t musicNextAt = 0, musicStreak = 0, musicBlockedUntil = 0;

struct MusicAsset {            // one thing to download per song
  char gaveUp[72] = "";        // song id the server has none for (404)
  uint32_t retryAt = 0;
  uint8_t fails = 0;
  void reset() { gaveUp[0] = 0; retryAt = 0; fails = 0; }
  bool due(const char* id, uint32_t now) const { return strcmp(gaveUp, id) && (int32_t)(now - retryAt) >= 0; }
  void ok() { fails = 0; retryAt = 0; }
  void later(uint32_t ms) { retryAt = millis() + ms; }
  void failed() { if (fails < 10) fails++; later(min<uint32_t>(2000UL << min<int>(fails, 4), MUSIC_BACKOFF_MAX_MS)); }
};
static MusicAsset musicJpgDl, musicLvlDl;

// 401 / 429 mean the same on every endpoint. Returns the wait, or 0 for other codes.
static uint32_t musicRefused(int code) {
  if (code != 401 && code != 429) return 0;
  MusicState s = code == 401 ? MUSIC_BADKEY : MUSIC_BLOCKED;
  uint32_t wait = code == 401 ? MUSIC_BADKEY_MS : MUSIC_BLOCKED_MS;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  music.fails++;
  if (music.state != s)
    Serial.println(code == 401 ? "[music] 401: wrong or missing key - set it on the lamp page; retrying every 60 s"
                               : "[music] 429: too many bad-key attempts - waiting 65 s");
  music.state = s;
  music.nextPollAt = millis() + wait;
  xSemaphoreGive(musicLock);
  musicNextAt = millis() + wait;
  if (code == 429) musicBlockedUntil = musicNextAt;
  return wait;
}

// One poll of /now. Sets musicNextAt.
static void musicPollNow() {
  static uint8_t body[2049];
  xSemaphoreTake(musicLock, portMAX_DELAY);
  bool haveKey = musicKey[0];
  bool https = strncmp(musicUrl, "https://", 8) == 0;
  xSemaphoreGive(musicLock);

  // No key yet: don't knock on the real server with a missing key (it counts as a bad attempt).
  // The keyless health check shows whether the connection and certificate work.
  if (!haveKey && https) {
    MusicReply r = musicGet("/api/health", body, sizeof body - 1);
    bool ok = r.code == 200;
    uint32_t wait = ok ? MUSIC_BADKEY_MS : MUSIC_BACKOFF_MAX_MS;
    xSemaphoreTake(musicLock, portMAX_DELAY);
    music.polls++;
    music.lastCode = r.code;
    if (!ok) music.fails++;
    music.state = ok ? MUSIC_BADKEY : MUSIC_UNREACHABLE;
    music.nextPollAt = millis() + wait;
    xSemaphoreGive(musicLock);
    musicNextAt = millis() + wait;
    return;
  }

  uint32_t sent = millis();
  MusicReply r = musicGet("/api/lamp/now", body, sizeof body - 1);
  uint32_t got = millis();
  xSemaphoreTake(musicLock, portMAX_DELAY);
  music.polls++;
  music.lastCode = r.code;
  xSemaphoreGive(musicLock);
  if (musicRefused(r.code)) { musicStreak = 0; return; }

  // Parse outside the lock.
  StaticJsonDocument<1536> doc;
  bool isApi = false;
  if (r.code == 200 && r.len) { body[r.len] = 0; isApi = !deserializeJson(doc, (const char*)body, r.len) && doc["playing"].is<bool>(); }

  uint32_t wait = MUSIC_POLL_MS;
  static bool heldOdd = false;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  // When Spotify is slow the server may briefly say "nothing", or report a paused craftikMusic
  // song instead. Such a reply is believed only when the next one agrees.
  bool odd = false;
  if (isApi && !doc["playing"].as<bool>() && (music.state == MUSIC_PLAYING || music.state == MUSIC_PAUSED)) {
    const char* src = doc["source"] | "";
    odd = !src[0] ? true : (!strcmp(music.source, "spotify") && !strcmp(src, "musike"));
  }
  if (odd && !heldOdd) {
    heldOdd = true;
    musicStreak = 0;                                  // keep showing what we had
  } else if (isApi) {
    heldOdd = false;
    musicStreak = 0;
    const char* id = doc["id"] | "";
    bool newSong = strcmp(id, music.id) != 0;
    if (newSong) {
      music.songChanges++;
      music.artReady = false;
      music.levels = LEVELS_WAITING;
    }
    strlcpy(music.id, id, sizeof music.id);
    strlcpy(music.title, doc["title"] | "", sizeof music.title);
    strlcpy(music.artist, doc["artist"] | "", sizeof music.artist);
    strlcpy(music.source, doc["source"] | "", sizeof music.source);
    JsonArray c = doc["colors"].as<JsonArray>();
    music.hasColors = !c.isNull() && c.size() == 4;
    if (music.hasColors)
      for (int i = 0; i < 4; i++)
        for (int j = 0; j < 3; j++) music.col[i][j] = constrain((int)(c[i][j] | 0), 0, 255);
    bool playing = doc["playing"].as<bool>();
    bool nothing = doc["source"].isNull() && !playing;
    music.state = nothing ? MUSIC_NOTHING : playing ? MUSIC_PLAYING : MUSIC_PAUSED;
    music.progressMs = doc["progress_ms"] | 0UL;
    music.durationMs = doc["duration_ms"] | 0UL;
    // The server read the position about half a round trip ago (a handshake would skew that).
    music.progressAt = got - min<uint32_t>((got - sent) / 2, 250);
    if (newSong && !nothing) Serial.printf("[music] now: %s (%s)\n", music.title, music.source);
  } else {
    music.fails++;
    musicStreak++;
    wait = min<uint32_t>(MUSIC_POLL_MS << min<uint32_t>(musicStreak - 1, 3), MUSIC_BACKOFF_MAX_MS);
    if (musicStreak >= MUSIC_FAILS_BEFORE_IDLE) {
      MusicState s = (r.code == 404 || r.code == 200) ? MUSIC_NOTAPI : MUSIC_UNREACHABLE;
      if (music.state != s) Serial.printf("[music] %s (HTTP %d) - showing the default light\n",
                                          s == MUSIC_NOTAPI ? "server answers but not with the lamp API" : "server unreachable", r.code);
      music.state = s;
    }
    // Fewer failures than that: keep showing what we had.
  }
  music.nextPollAt = millis() + wait;
  xSemaphoreGive(musicLock);
  musicNextAt = millis() + wait;
}

// A reply for another song: the track changed between requests. Ask /now again soon.
static bool musicStale(const MusicReply& r, const char* id, MusicAsset& a) {
  if (r.trackId == id) return false;
  if (a.fails < 10) a.fails++;
  a.later(1500UL * a.fails);                      // slower each time, in case it never matches
  if ((int32_t)(musicNextAt - millis()) > 1000) musicNextAt = millis() + 500;
  return true;
}

static void musicFetchJpg(const char* id) {
  std::unique_ptr<uint8_t[]> tmp(new (std::nothrow) uint8_t[MUSIC_JPG_MAX]);
  if (!tmp) { musicJpgDl.failed(); return; }
  MusicReply r = musicGet("/api/lamp/art?format=jpg&size=176", tmp.get(), MUSIC_JPG_MAX);
  if (musicRefused(r.code)) return;
  if (r.code == 404) { strlcpy(musicJpgDl.gaveUp, id, sizeof musicJpgDl.gaveUp); return; }
  if (r.code != 200 || r.len < 4 || tmp[0] != 0xFF || tmp[1] != 0xD8) { musicJpgDl.failed(); return; }
  if (musicStale(r, id, musicJpgDl)) return;
  uint8_t* exact = new (std::nothrow) uint8_t[r.len];
  if (!exact) { musicJpgDl.failed(); return; }
  memcpy(exact, tmp.get(), r.len);
  std::shared_ptr<uint8_t> img(exact, std::default_delete<uint8_t[]>());
  xSemaphoreTake(musicLock, portMAX_DELAY);
  musicJpg = img;
  musicJpgLen = r.len;
  strlcpy(musicJpgId, id, sizeof musicJpgId);
  if (strcmp(music.id, id) == 0) music.artReady = true;
  xSemaphoreGive(musicLock);
  musicJpgDl.ok();
}

// Does the visualiser need a (new) chunk for this position?
static bool musicNeedLevels(const char* id, uint32_t pos) {
  bool need;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  if (strcmp(id, musicLvlId)) need = true;
  else {
    uint32_t end = musicLvlFrom + (uint32_t)(musicLvlCount * 1000L / musicLvlFps);
    if (pos < musicLvlFrom) need = true;                                  // seeked back
    else if (musicLvlEnd) need = pos > end + 2000 && musicLvlCount > 0;
    else need = pos + MUSIC_LEVEL_AHEAD_MS > end;                         // running out, or seeked ahead
  }
  xSemaphoreGive(musicLock);
  return need;
}

static void musicFetchLevels(const char* id, uint32_t pos) {
  static uint8_t tmp[MUSIC_LEVEL_FRAMES * MUSIC_BANDS];
  char path[80];
  uint32_t from = pos > 500 ? pos - 500 : 0;
  snprintf(path, sizeof path, "/api/lamp/levels?from=%u&seconds=%d", (unsigned)from, MUSIC_LEVEL_SECONDS);
  MusicReply r = musicGet(path, tmp, sizeof tmp);
  if (musicRefused(r.code)) return;
  if (r.code == 202) { musicLvlDl.later(1500); return; }                  // still being measured
  if (r.code == 404) {
    strlcpy(musicLvlDl.gaveUp, id, sizeof musicLvlDl.gaveUp);
    xSemaphoreTake(musicLock, portMAX_DELAY);
    if (strcmp(music.id, id) == 0) music.levels = LEVELS_NONE;
    xSemaphoreGive(musicLock);
    return;
  }
  if (r.code != 200 || r.len % MUSIC_BANDS) { musicLvlDl.failed(); return; }
  if (musicStale(r, id, musicLvlDl)) return;
  int fps = r.fps >= 1 && r.fps <= 20 ? r.fps : 10;
  int count = r.len / MUSIC_BANDS;
  xSemaphoreTake(musicLock, portMAX_DELAY);
  memcpy(musicLvl, tmp, r.len);
  musicLvlCount = count;
  musicLvlFps = fps;
  musicLvlFrom = r.fromMs >= 0 ? (uint32_t)r.fromMs : from;
  musicLvlEnd = count < MUSIC_LEVEL_SECONDS * fps - fps;                  // short chunk: song ends here
  strlcpy(musicLvlId, id, sizeof musicLvlId);
  if (strcmp(music.id, id) == 0 && count) music.levels = LEVELS_READY;
  xSemaphoreGive(musicLock);
  musicLvlDl.ok();
  musicLvlDl.later(1000);                                                 // never hammer, whatever comes back
}

// Called repeatedly by the network task. Does at most one request per call.
inline void musicService() {
  static bool wasActive = false;
  bool active = musicActive;
  uint32_t now = millis();
  bool changed = musicSettingsChanged;
  if (musicConn && (!active || changed)) musicDisconnect();   // free TLS memory / drop the old server
  if (active && (!wasActive || changed)) {
    // Fresh start: forget the old song so stale colours never flash up. A 429 hold stays.
    musicSettingsChanged = false;
    bool held = musicBlockedUntil - now - 1 < MUSIC_BLOCKED_MS;    // only a hold that is really pending
    xSemaphoreTake(musicLock, portMAX_DELAY);
    music.state = held ? MUSIC_BLOCKED : MUSIC_CONNECTING;
    music.hasColors = music.artReady = false;
    music.levels = LEVELS_WAITING;
    music.id[0] = 0; music.title[0] = 0; music.artist[0] = 0; music.source[0] = 0;
    music.progressMs = music.durationMs = 0;
    musicLvlId[0] = 0; musicLvlCount = 0;
    if (changed) { musicJpg.reset(); musicJpgLen = 0; musicJpgId[0] = 0; }
    xSemaphoreGive(musicLock);
    musicJpgDl.reset(); musicLvlDl.reset();
    musicNextAt = held ? musicBlockedUntil : now;
    musicStreak = 0;
  }
  wasActive = active;
  if (!active) return;
  if ((int32_t)(now - musicNextAt) >= 0) { musicPollNow(); return; }

  // Between polls: fetch whatever the current song still needs.
  static MusicInfo m;
  musicSnapshot(m);
  if ((m.state != MUSIC_PLAYING && m.state != MUSIC_PAUSED) || !m.id[0] || musicStreak) return;
  if (musicWantLevels) {
    uint32_t pos = musicPosition(m, now);
    if (musicLvlDl.due(m.id, now) && musicNeedLevels(m.id, pos)) { musicFetchLevels(m.id, pos); return; }
  }
  if (musicCardSeen && now - musicCardSeen < MUSIC_CARD_HOLD_MS) {
    bool cached;
    xSemaphoreTake(musicLock, portMAX_DELAY);
    cached = musicJpg && strcmp(musicJpgId, m.id) == 0;
    if (cached && strcmp(music.id, m.id) == 0) music.artReady = true;
    xSemaphoreGive(musicLock);
    if (!cached && musicJpgDl.due(m.id, now)) musicFetchJpg(m.id);
  }
}
