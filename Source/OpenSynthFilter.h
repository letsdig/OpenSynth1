#pragma once
#include <algorithm>
#include <cmath>
#include <juce_audio_basics/juce_audio_basics.h>

// Fast sine approximation (max abs error ~1.5e-4 over [-2pi, 2pi]) used for
// oscillator waveforms and filter-coefficient pre-warping where the libm
// implementation was a measurable per-voice/per-sample CPU cost.
static inline float fastSin(float x) {
  const float pi = juce::MathConstants<float>::pi;
  const float twoPi = juce::MathConstants<float>::twoPi;
  const float halfPi = juce::MathConstants<float>::halfPi;

  if (x > pi)
    x -= twoPi;
  else if (x < -pi)
    x += twoPi;

  if (x > halfPi)
    x = pi - x;
  else if (x < -halfPi)
    x = -pi - x;

  const float x2 = x * x;
  return x * (1.0f +
              x2 * (-0.16666667f +
                    x2 * (0.008333333f - x2 * 0.0001984127f)));
}

/**
 * OpenSynth1 Tribute Filter Engine
 *
 * Modes:
 *  0: LP12 (12dB State Variable Lowpass, 2x oversampled)
 *  1: LP24 (24dB 4-pole cascaded filter with negative feedback)
 *  2: HP12 (12dB State Variable Highpass, 2x oversampled)
 *  3: BP12 (12dB State Variable Bandpass, 2x oversampled)
 *  4: LPDL (VA Diode Ladder with DC blocker, Padé diode saturation, dynamic
 * oversampling)
 */
class OpenSynthFilter {
public:
  OpenSynthFilter() {
    initCutoffTable();
    reset();
  }

  void reset() {
    svfS1 = 0.0f;
    svfS2 = 0.0f;

    for (int i = 0; i < 4; ++i) {
      lp24S[i] = 0.0f;
      lpdlV[i] = 0.0f;
    }

    for (int i = 0; i < 3; ++i) {
      lp24SPrev[i] = 0.0f;
    }

    lp24InPrev = 0.0f;
    lpdlVHp = 0.0f;
    limiterEnv = 0.0f;

    // Invalidate cached (control-rate) filter coefficients so the first
    // sample after a reset recomputes them against the new cutoff/resonance.
    coeffCounter = 0;
    cachedCutoff = -1.0f;
    cachedFRes = -1.0f;
  }

  /**
   * Compute modulated filter cutoff frequency in Hz.
   * Pivot note is MIDI note 48 (C3).
   * Bounded to table index [0, 1023].
   */
  static float calculateCutoffHz(float rawCutoff127, int midiNote,
                                 float rawTrack127, float rawAmt127,
                                 float envVal, float lfoMod) {
    float baseIdx =
        juce::jlimit(0.0f, 1023.0f, rawCutoff127 * (1023.0f / 127.0f));

    float trackDelta = 0.0f;
    if (rawTrack127 > 0.5f) {
      float trackRatio = rawTrack127 / 64.0f;
      float semiOffset = (float)(midiNote - 48); // Pivot su C3 (MIDI note 48)
      trackDelta = semiOffset * trackRatio * 8.483383f;
    }

    float amtNormalized = (rawAmt127 - 64.0f) / 63.0f;
    float envDelta = envVal * amtNormalized * 1023.0f;

    float combinedIdx =
        juce::jlimit(0.0f, 1023.0f, baseIdx + trackDelta + envDelta);

    // LFO cutoff modulation in musical pitch units (160 indices = ~1.57 octaves max at 100% depth).
    // Symmetrical and stable across all cutoff settings, avoiding wild exaggerated swings on low-cutoff pads.
    float targetIdx = juce::jlimit(0.0f, 1023.0f, combinedIdx + lfoMod * 160.0f);

    int i0 = (int)targetIdx;
    int i1 = std::min(1023, i0 + 1);
    float frac = targetIdx - (float)i0;
    return cutoffTable[i0] + frac * (cutoffTable[i1] - cutoffTable[i0]);
  }

  float processSample(float inSample, float cutoffHz, float fRes, int fType,
                      float sampleRate) {
    float filtered = 0.0f;

    switch (fType) {
    case 0: // LP12
    case 2: // HP12
    case 3: // BP12
      filtered = processSVF12(inSample, cutoffHz, fRes, fType, sampleRate);
      break;
    case 1: // LP24
      filtered = processLP24(inSample, cutoffHz, fRes, sampleRate);
      break;
    case 4: // LPDL
      filtered = processLPDL(inSample, cutoffHz, fRes, sampleRate);
      break;
    }

    // Peak Limiter Feed-forward
    float excess = std::max(0.0f, std::abs(filtered) - 1.1f);
    limiterEnv = limiterEnv * 0.995f + excess * 0.005f;
    float limiterGain = 1.1f / (1.1f + limiterEnv);
    return filtered * limiterGain;
  }

private:
  // Control-rate coefficient update: transcendental filter coefficients are
  // recomputed only every kCoeffUpdatePeriod samples (or earlier when the
  // cutoff/resonance moved beyond a small tolerance) instead of every sample,
  // removing an expensive sin/exp/tan/log per voice per sample.
  static constexpr int kCoeffUpdatePeriod = 16;

  bool coeffsStale(float cutoffHz, float fRes) {
    --coeffCounter;
    bool stale = (coeffCounter <= 0) ||
                 (std::fabs(cutoffHz - cachedCutoff) > 8.0f) ||
                 (std::fabs(fRes - cachedFRes) > 0.02f);
    if (stale) {
      coeffCounter = kCoeffUpdatePeriod;
      cachedCutoff = cutoffHz;
      cachedFRes = fRes;
    }
    return stale;
  }

  // =========================================================================
  // Mode 0, 2, 3: 12dB Chamberlin SVF
  // =========================================================================
  float processSVF12(float inSample, float cutoffHz, float fRes, int fType,
                     float sampleRate) {
    cutoffHz = std::max(15.0f, cutoffHz);

    float F;
    if (coeffsStale(cutoffHz, fRes)) {
      F = 2.0f * fastSin(juce::MathConstants<float>::pi * cutoffHz /
                         (2.0f * sampleRate));
      F = juce::jlimit(0.0001f, 1.414f, F);
      svfF = F;
    } else {
      F = svfF;
    }

    float fMul = 1.0f - 0.35f * fRes;
    float R = fRes - 1.0f;

    float xIn = inSample * fMul;

    // Sub-step 1
    float satS2 = diodePade(svfS2);
    svfS1 += F * svfS2;
    float hp1 = xIn - svfS1 + R * satS2;
    float bp1 = svfS2 + F * hp1;

    // Sub-step 2
    float satBp1 = diodePade(bp1);
    svfS1 += F * bp1;
    float hp2 = xIn - svfS1 + R * satBp1;
    svfS2 = bp1 + F * hp2;

    if (fRes > 0.9f || !std::isfinite(svfS1) || !std::isfinite(svfS2)) {
      if (!std::isfinite(svfS1))
        svfS1 = 0.0f;
      if (!std::isfinite(svfS2))
        svfS2 = 0.0f;
      svfS1 = juce::jlimit(-20.0f, 20.0f, svfS1);
      svfS2 = juce::jlimit(-20.0f, 20.0f, svfS2);
    }

    if (fType == 2)
      return hp2; // HP12
    else if (fType == 3)
      return svfS2; // BP12
    return svfS1;   // LP12
  }

  // =========================================================================
  // Mode 1: LP24 4-pole cascaded
  // =========================================================================
  float processLP24(float inSample, float cutoffHz, float fRes,
                    float sampleRate) {
    cutoffHz = std::max(15.0f, cutoffHz);

    float c1, ca, resScale;
    if (coeffsStale(cutoffHz, fRes)) {
      float w = (2.0f * cutoffHz) / sampleRate;
      w = juce::jlimit(0.0001f, 0.95f, w);

      // Filter tuning constants
      const float C_3_6 = 3.6f;
      const float C_1_6 = 1.6f;
      const float C_4_3 = 4.3f;
      const float C_LN4 = 1.386249f;

      c1 = C_3_6 * w - C_1_6 * w * w - 1.0f;
      ca = (c1 + 1.0f) * 0.5f;

      float wRes = (C_4_3 * w - 2.5f * w * w) * 0.5f;
      float expVal = (1.0f - wRes) * C_LN4;
      resScale = fRes * std::exp(juce::jlimit(-10.0f, 10.0f, expVal));

      lp24C1 = c1;
      lp24Ca = ca;
      lp24ResScale = resScale;
    } else {
      c1 = lp24C1;
      ca = lp24Ca;
      resScale = lp24ResScale;
    }

    // Non-linear diode saturation in the resonance feedback path
    float satFb = diodePade(lp24S[3]);
    float x = inSample - resScale * satFb;

    float s0 = (x + lp24InPrev) * ca - c1 * lp24S[0];
    lp24InPrev = x;
    lp24S[0] = s0;

    float s1 = (s0 + lp24SPrev[0]) * ca - c1 * lp24S[1];
    lp24SPrev[0] = s0;
    lp24S[1] = s1;

    float s2 = (s1 + lp24SPrev[1]) * ca - c1 * lp24S[2];
    lp24SPrev[1] = s1;
    lp24S[2] = s2;

    float s3 = (s2 + lp24SPrev[2]) * ca - c1 * lp24S[3];
    lp24SPrev[2] = s2;
    lp24S[3] = s3;

    if (fRes > 0.9f || !std::isfinite(lp24S[3])) {
      for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(lp24S[i]))
          lp24S[i] = 0.0f;
        lp24S[i] = juce::jlimit(-20.0f, 20.0f, lp24S[i]);
      }
    }

    // Passband gain compensation: 4-pole cascaded filters naturally drop in volume
    // as resonance increases. Compensate so resonant presets retain punch and body.
    float resComp = 1.0f + 0.5f * fRes;
    return lp24S[3] * resComp;
  }

  // =========================================================================
  // Mode 4: Diode Ladder VA Model
  // =========================================================================
  static inline float diodePade(float u) {
    if (u < -3.0f)
      return -9.0f / 7.0f;
    if (u > 3.0f)
      return 9.0f / 7.0f;
    return (u * (u * u + 27.0f)) / (7.0f * (u * u + 3.0f));
  }

  float processLPDL(float inSample, float cutoffHz, float fRes,
                    float sampleRate) {
    int os = (sampleRate <= 48000.0f) ? 2 : 1;
    float fsEff = sampleRate * (float)os;

    float G, gHalf, d1, e1, d2, e2, d3, hpCoeff, hpDenom, kRes, makeupGain;
    if (coeffsStale(cutoffHz, fRes)) {
      float fc = std::min(cutoffHz * 1.5f, sampleRate * 0.45f);
      fc = std::max(15.0f, fc);

      float g = std::tan(juce::MathConstants<float>::pi * fc / fsEff);
      g = juce::jlimit(0.0001f, 10.0f, g);

      kRes = fRes * 15.0f;
      makeupGain = ((float)os * 0.65f) * (1.0f + 3.0f * fRes);

      float fHp = 30.0f;
      if (cutoffHz >= 300.0f) {
        fHp = 120.0f;
      } else if (cutoffHz > 100.0f) {
        float t = (std::log(cutoffHz) - std::log(100.0f)) /
                  (std::log(300.0f) - std::log(100.0f));
        fHp = std::exp(std::log(30.0f) + t * (std::log(120.0f) - std::log(30.0f)));
      }
      float gHp = std::tan(juce::MathConstants<float>::pi * fHp / fsEff);
      hpCoeff = 2.0f * gHp / (1.0f + gHp);
      hpDenom = 1.0f / (1.0f + gHp);

      G = g / (1.0f + g);
      gHalf = G * 0.5f;

      d1 = 1.0f / (1.0f - gHalf * gHalf);
      e1 = d1 * gHalf;
      d2 = 1.0f / (1.0f - e1 * gHalf);
      e2 = d2 * gHalf;
      d3 = 1.0f / (1.0f - e2 * gHalf);

      lpdlG = G;
      lpdlGhalf = gHalf;
      lpdlD1 = d1;
      lpdlE1 = e1;
      lpdlD2 = d2;
      lpdlE2 = e2;
      lpdlD3 = d3;
      lpdlHpCoeff = hpCoeff;
      lpdlHpDenom = hpDenom;
      lpdlKRes = kRes;
      lpdlMakeupGain = makeupGain;
    } else {
      G = lpdlG;
      gHalf = lpdlGhalf;
      d1 = lpdlD1;
      e1 = lpdlE1;
      d2 = lpdlD2;
      e2 = lpdlE2;
      d3 = lpdlD3;
      hpCoeff = lpdlHpCoeff;
      hpDenom = lpdlHpDenom;
      kRes = lpdlKRes;
      makeupGain = lpdlMakeupGain;
    }

    float outSample = 0.0f;

    for (int step = 0; step < os; ++step) {
      float xIn = (step == 0) ? inSample : 0.0f;

      float fbRaw = lpdlV[3] * kRes;
      float hpOut = fbRaw - lpdlVHp;
      lpdlVHp += hpCoeff * hpOut;
      float fb = hpOut * hpDenom;

      float p1 = lpdlV[0] + gHalf * lpdlV[1];
      float p2 = (lpdlV[1] + gHalf * lpdlV[2]) * d1 + e1 * p1;
      float p3 = (lpdlV[2] + gHalf * lpdlV[3]) * d2 + e2 * p2;
      float p4 = lpdlV[3] * d3 + (d3 * gHalf) * p3;

      float uIn = (xIn - fb - G * p4);
      float satOut = diodePade(uIn);

      float du0 = (satOut - lpdlV[0]);
      float du1 = (lpdlV[0] - lpdlV[1]);
      float du2 = (lpdlV[1] - lpdlV[2]);
      float du3 = (lpdlV[2] - lpdlV[3]);

      lpdlV[0] += G * (du0 - gHalf * du1);
      lpdlV[1] += G * (du1 - gHalf * du2);
      lpdlV[2] += G * (du2 - gHalf * du3);
      lpdlV[3] += G * du3;

      for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(lpdlV[i]))
          lpdlV[i] = 0.0f;
        lpdlV[i] = juce::jlimit(-15.0f, 15.0f, lpdlV[i]);
      }
      if (!std::isfinite(lpdlVHp))
        lpdlVHp = 0.0f;
      lpdlVHp = juce::jlimit(-15.0f, 15.0f, lpdlVHp);

      outSample = lpdlV[3];
    }

    return outSample * makeupGain;
  }

  // =========================================================================
  // Cutoff Table a 1024 punti (15.0 Hz a 16000.0 Hz, ratio 1066.66667)
  // =========================================================================
  static inline float cutoffTable[1025];
  static inline bool tableInitialized = false;

  static void initCutoffTable() {
    if (tableInitialized)
      return;
    double ratio = 1066.6666666666667; 
    for (int i = 0; i <= 1024; ++i) {
      cutoffTable[i] = (float)(15.0 * std::pow(ratio, (double)i / 1024.0));
    }
    tableInitialized = true;
  }

  float svfS1 = 0.0f;
  float svfS2 = 0.0f;

  float lp24S[4] = {0.0f};
  float lp24InPrev = 0.0f;
  float lp24SPrev[3] = {0.0f};

  float lpdlV[4] = {0.0f};
  float lpdlVHp = 0.0f;

  float limiterEnv = 0.0f;

  // Cached control-rate filter coefficients (see coeffsStale()).
  float svfF = 0.0f;
  float lp24C1 = 0.0f;
  float lp24Ca = 0.0f;
  float lp24ResScale = 0.0f;

  float lpdlG = 0.0f;
  float lpdlGhalf = 0.0f;
  float lpdlD1 = 0.0f, lpdlE1 = 0.0f, lpdlD2 = 0.0f, lpdlE2 = 0.0f,
        lpdlD3 = 0.0f;
  float lpdlHpCoeff = 0.0f, lpdlHpDenom = 0.0f;
  float lpdlKRes = 0.0f, lpdlMakeupGain = 0.0f;

  float cachedCutoff = -1.0f;
  float cachedFRes = -1.0f;
  int coeffCounter = 0;
};