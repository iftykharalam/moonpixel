// Motion for the music modes. The moon-shaped diffuser blends the 4 LEDs into ONE light, so all
// four always show the same colour, and everything happens over time:
//   - a colour "tour": the cover's colours one after another, never side by side;
//   - for the visualiser, the whole moon pulses with the low end. The level data arrives early,
//     so the light starts rising BEFORE a beat and can rise gently yet still peak on time;
//   - a steady song clock that eases toward each new server position instead of jumping to it;
//   - time-based rise and fall, then a second smoothing stage to round off the corners;
//   - with no level data (Spotify, or still loading) the moon breathes softly. That is NOT
//     synced to the song.
// Plain C++ (no Arduino calls) so it can be simulated on a computer.
#pragma once
#include <math.h>

// Which of the 4 cover colours is showing, where `phase` (0..1) is one whole tour. The first
// (most prominent) colour gets two turns of five. Each turn holds, then glides to the next.
inline void tourColours(float phase, int& from, int& to, float& blend) {
  static const int ORDER[5] = {0, 1, 0, 2, 3};
  float x = (phase - floorf(phase)) * 5.0f;
  int slot = (int)x % 5;
  float f = x - floorf(x);
  float u = f < 0.55f ? 0.0f : (f - 0.55f) / 0.45f;
  from = ORDER[slot];
  to = ORDER[(slot + 1) % 5];
  blend = u * u * (3.0f - 2.0f * u);
}

struct VisualSmoother {
  float env = 0.5f, out = 0.5f;         // brightness drive 0..1
  float tint = 0;                       // 0..1: how much high sound there is (shifts the colour)
  float mix = 0;                        // 0 = steady light (paused / stopped), 1 = moving
  float live = 0;                       // 0 = soft breathing, 1 = real levels
  float softPhase = 0;
  double clockMs = -1;                  // smoothed song position

  void reset() { *this = VisualSmoother(); }

  // Position to read levels at, given the server-derived position.
  double clock(double serverMs, float dtMs, bool playing) {
    if (clockMs < 0 || fabs(serverMs - clockMs) > 1200) clockMs = serverMs;     // new song or seek
    else if (playing) {
      clockMs += dtMs;
      clockMs += (serverMs - clockMs) * fminf(1.0f, dtMs / 1500.0f);
    } else clockMs = serverMs;
    return clockMs;
  }

  static float ease(float dtMs, float tauMs) { return 1.0f - expf(-dtMs / tauMs); }
  static float drive(const float* b) { return 0.70f * b[0] + 0.18f * b[1] + 0.12f * b[2]; }  // bass first

  // now/ahead: the 5 levels (0..1, bass to treble) at the clock and ~120 ms later, or nullptr.
  void step(float dtMs, bool playing, const float* now, const float* ahead, int speed) {
    if (dtMs > 100) dtMs = 100;
    mix += ((playing ? 1.0f : 0.0f) - mix) * ease(dtMs, 450);
    live += ((now ? 1.0f : 0.0f) - live) * ease(dtMs, 600);
    softPhase += dtMs / (4600.0f - 280.0f * (speed - 1));                       // 4.6 s .. 2.1 s
    softPhase -= floorf(softPhase);
    float soft = 0.58f + 0.30f * sinf(6.2831853f * softPhase);
    float target = soft, high = 0;
    if (now) {
      float t = drive(now);
      if (ahead) t = fmaxf(t, 0.9f * drive(ahead));                             // anticipate
      t = powf(fminf(t, 1.0f), 1.5f);                                           // deeper dips
      target = soft + (t - soft) * live;
      high = fmaxf(now[3], now[4]) * live;
    }
    float release = 300.0f - 15.0f * (speed - 4);                               // 345 .. 210 ms
    env += (target - env) * ease(dtMs, target > env ? 75.0f : release);
    out += (env - out) * ease(dtMs, 45.0f);
    tint += (high - tint) * ease(dtMs, 450.0f);
  }

  // Brightness factor for the whole moon.
  float gain() const {
    float v = out < 0 ? 0 : out > 1 ? 1 : out;
    return 1.0f + (0.14f + 0.86f * v - 1.0f) * mix;
  }
};
