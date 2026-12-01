// Sky mode: the lamp follows the real sky at your location.
//
//  * Time comes from the internet (NTP). Sun elevation and moon phase are calculated on the lamp
//    from the time and your coordinates (accurate to about a degree - plenty for colours).
//  * Weather (cloud cover + conditions) comes from Open-Meteo (free, no account) every 15 min.
//    Only the coordinates are sent.
//  * The colour is a blend of keyframes by sun elevation (night -> twilight -> sunrise ->
//    golden hour -> day), then softened by clouds, tinted by rain/fog, with gentle flashes in a
//    thunderstorm. At night the moon phase sets how bright the "moonlight" is.
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>

struct SkyState {
  bool timeOk = false;
  float sunEl = -90.0f;          // degrees above the horizon
  bool morning = true;           // sun rising (true) or setting (false)
  float moonIllum = 0.0f;        // 0 new moon .. 1 full moon
  int cloud = -1;                // % cloud cover, -1 = unknown
  int wcode = -1;                // WMO weather code, -1 = unknown
  uint32_t lastFetch = 0, lastFetchOk = 0;
  bool lastOk = false;           // did the most recent fetch succeed?
  char lastErr[48] = "";          // fixed buffer: written by the network task, read by the loop
  const char* phase = "Waiting for time";
};
SkyState sky;

constexpr uint32_t SKY_WEATHER_EVERY_MS = 15UL * 60 * 1000;   // weather refresh
constexpr uint32_t SKY_WEATHER_RETRY_MS = 60UL * 1000;        // after a failed fetch

void skyBeginTime() { configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com"); }

// Sun elevation + moon phase for the current time (UTC) at lat/lon.
void skyUpdateAstro(float lat, float lon) {
  time_t t = time(nullptr);
  sky.timeOk = t > 1700000000;               // before NTP answers, the clock reads 1970
  if (!sky.timeOk) return;
  const double D = PI / 180.0;
  double n = t / 86400.0 + 2440587.5 - 2451545.0;          // days since J2000
  double L = fmod(280.460 + 0.9856474 * n, 360.0);
  double g = fmod(357.528 + 0.9856003 * n, 360.0) * D;
  double lam = (L + 1.915 * sin(g) + 0.020 * sin(2 * g)) * D;
  double eps = (23.439 - 0.0000004 * n) * D;
  double ra = atan2(cos(eps) * sin(lam), cos(lam));
  double dec = asin(sin(eps) * sin(lam));
  double gmst = fmod(18.697374558 + 24.06570982441908 * n, 24.0);
  if (gmst < 0) gmst += 24.0;
  double ha = (gmst * 15.0 + lon) * D - ra;
  ha = atan2(sin(ha), cos(ha));                             // -pi..pi
  double la = lat * D;
  sky.sunEl = asin(sin(la) * sin(dec) + cos(la) * cos(dec) * cos(ha)) / D;
  sky.morning = ha < 0;
  double ph = fmod((n - 5.26) / 29.530588853, 1.0);         // new moon 2000-01-06 18:14 UTC
  if (ph < 0) ph += 1.0;
  sky.moonIllum = (1.0 - cos(2.0 * PI * ph)) / 2.0;
}

// Current cloud cover + weather code from Open-Meteo. Blocking (a few seconds at most).
bool skyFetchWeather(float lat, float lon) {
  sky.lastFetch = millis();
  sky.lastOk = false;
  WiFiClientSecure tls;
  tls.setInsecure();                         // public weather data: no certificate store needed
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(lat, 3) +
               "&longitude=" + String(lon, 3) + "&current=cloud_cover,weather_code";
  if (!http.begin(tls, url)) { strlcpy(sky.lastErr, "could not start request", sizeof sky.lastErr); return false; }
  int code = http.GET();
  if (code != 200) { snprintf(sky.lastErr, sizeof sky.lastErr, "HTTP %d", code); http.end(); return false; }
  String b = http.getString();
  http.end();
  int c = b.indexOf("\"current\":{");
  if (c < 0) { strlcpy(sky.lastErr, "unexpected reply", sizeof sky.lastErr); return false; }
  auto num = [&](const char* key) -> int {
    int k = b.indexOf(key, c);
    return k < 0 ? -1 : b.substring(k + strlen(key)).toInt();
  };
  sky.cloud = num("\"cloud_cover\":");
  sky.wcode = num("\"weather_code\":");
  sky.lastFetchOk = millis();
  sky.lastOk = true;
  sky.lastErr[0] = 0;
  Serial.printf("[sky] weather: %d%% cloud, code %d\n", sky.cloud, sky.wcode);
  return true;
}

// Target colour (0..1 each) and brightness factor (0..1) for the sky right now.
void skyColour(float& r, float& g, float& b, float& bright) {
  if (!sky.timeOk) { r = 1.0f; g = 0.70f; b = 0.35f; bright = 0.6f; sky.phase = "Waiting for time"; return; }
  struct K { float el, r, g, b, br; };
  static const K KF[] = {
    {-18, 0.30f, 0.40f, 0.85f, 0.22f},   // night: moonlight blue
    {-12, 0.20f, 0.22f, 0.72f, 0.24f},   // deep twilight: indigo
    { -6, 0.38f, 0.26f, 0.78f, 0.34f},   // violet-blue
    { -2, 0.95f, 0.36f, 0.48f, 0.50f},   // first light: pink
    {  2, 1.00f, 0.40f, 0.12f, 0.66f},   // sun on the horizon: orange
    {  8, 1.00f, 0.60f, 0.28f, 0.84f},   // golden hour
    { 20, 1.00f, 0.80f, 0.58f, 1.00f},   // morning / afternoon: warm white
    { 45, 1.00f, 0.90f, 0.78f, 1.00f},   // high sun: daylight
  };
  const int N = sizeof(KF) / sizeof(KF[0]);
  float e = sky.sunEl;
  if (e <= KF[0].el) { r = KF[0].r; g = KF[0].g; b = KF[0].b; bright = KF[0].br; }
  else if (e >= KF[N - 1].el) { r = KF[N - 1].r; g = KF[N - 1].g; b = KF[N - 1].b; bright = KF[N - 1].br; }
  else {
    int i = 0;
    while (e > KF[i + 1].el) i++;
    float f = (e - KF[i].el) / (KF[i + 1].el - KF[i].el);
    r = KF[i].r + (KF[i + 1].r - KF[i].r) * f;
    g = KF[i].g + (KF[i + 1].g - KF[i].g) * f;
    b = KF[i].b + (KF[i + 1].b - KF[i].b) * f;
    bright = KF[i].br + (KF[i + 1].br - KF[i].br) * f;
  }
  if (!sky.morning && e > -6 && e < 10) { g *= 0.85f; b *= 0.80f; }     // dusk is redder than dawn
  if (e < -6) bright *= 0.6f + 0.4f * sky.moonIllum;                    // brighter on a full moon

  if (sky.cloud >= 0) {                                                 // clouds: greyer, dimmer
    float c = sky.cloud / 100.0f;
    float lum = 0.30f * r + 0.59f * g + 0.11f * b;
    float k = 0.55f * c;
    r += (lum * 0.95f - r) * k; g += (lum - g) * k; b += (lum * 1.05f - b) * k;
    bright *= 1.0f - 0.30f * c;
  }
  int w = sky.wcode;
  if ((w >= 51 && w <= 67) || (w >= 80 && w <= 82)) { b += 0.15f * (1.0f - b); r *= 0.90f; }   // rain
  if (w == 45 || w == 48) { float m = (r + g + b) / 3; r += (m - r) * 0.5f; g += (m - g) * 0.5f; b += (m - b) * 0.5f; }  // fog

  sky.phase = e < -12 ? "Night" : e < -6 ? "Late twilight" : e < -0.8f ? (sky.morning ? "Dawn" : "Dusk")
            : e < 6 ? (sky.morning ? "Sunrise" : "Sunset") : e < 15 ? "Golden hour" : "Daytime";
}
