// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#include "Equalizer.h"

#include <algorithm>
#include <cmath>

// -Wsign-conversion を局所抑制：本ファイルは std::array を int の帯/段/ch インデックスで添字する DSP
//  ループが多く、JUCE の int API（getWritePointer 等）と std::array(size_t) の境界で int↔size_t が
//  必然的に混在する。個別キャストすると逆に getWritePointer(int) 側で別の変換警告が連鎖するため、JUCE
//  本体と同様にファイル単位で抑制する（インデックスは常に小さい正値で安全）。
JUCE_BEGIN_IGNORE_WARNINGS_GCC_LIKE ("-Wsign-conversion")

namespace ze::dsp {

namespace {

using Coeffs = juce::dsp::IIR::ArrayCoefficients<double>;

// Bell / Shelf / Notch のための biquad 係数
std::array<double, 6> makeToneCoeffs(const Equalizer::BandSpec& spec, double sampleRate)
{
    const double sr   = sampleRate;
    const double f    = juce::jlimit(10.0,  sr * 0.49, static_cast<double>(spec.freqHz));
    const double q    = juce::jlimit(0.1,   18.0,      static_cast<double>(spec.q));
    const double g    = juce::jlimit(-32.0, 32.0,      static_cast<double>(spec.gainDb));
    const double gLin = juce::Decibels::decibelsToGain(g);

    using Type = Equalizer::Type;
    switch (spec.type)
    {
        case Type::Bell:      return Coeffs::makePeakFilter (sr, f, q, gLin);
        case Type::LowShelf:  return Coeffs::makeLowShelf   (sr, f, q, gLin);
        case Type::HighShelf: return Coeffs::makeHighShelf  (sr, f, q, gLin);
        case Type::Notch:     return Coeffs::makeNotch      (sr, f, q);
        // HighPass / LowPass はトーン系ではなく makeHpLpBiquad/makeHpLpFirstOrder で処理する。
        //  ここに来た場合は下のフォールバック（フラットな Peak）を返す。
        case Type::HighPass:
        case Type::LowPass:
            break;
    }
    return Coeffs::makePeakFilter(sr, f, q, 1.0);
}

// HP/LP 用 biquad（resonance Q を gainDb から導出）
std::array<double, 6> makeHpLpBiquad(Equalizer::Type type, double sampleRate, double freqHz, double Q)
{
    const double sr = sampleRate;
    const double f  = juce::jlimit(10.0, sr * 0.49, freqHz);
    const double q  = juce::jlimit(0.1,  18.0,      Q);
    if (type == Equalizer::Type::HighPass) return Coeffs::makeHighPass(sr, f, q);
    return Coeffs::makeLowPass(sr, f, q);
}

// HP/LP 用 1st-order フィルタ
std::array<double, 4> makeHpLpFirstOrder(Equalizer::Type type, double sampleRate, double freqHz)
{
    const double sr = sampleRate;
    const double f  = juce::jlimit(10.0, sr * 0.49, freqHz);
    if (type == Equalizer::Type::HighPass) return Coeffs::makeFirstOrderHighPass(sr, f);
    return Coeffs::makeFirstOrderLowPass(sr, f);
}

// HP/LP gain knob 値 → Butterworth Q への乗算係数。
//   0 dB → 1.0 (pure Butterworth = maximally flat)
//   + で各段 Q 拡大（共振増）、− で damping 強化。
inline double resonanceScaleFromGainDb(double gainDb) noexcept
{
    return std::pow(10.0, gainDb / 20.0);
}

// Butterworth n 次を biquad 段に分解した各段の Q 値。式: 1 / (2·sin((2k-1)π/(2n)))。
// 最大段数は kMaxBiquads = 4 (48 dB/oct = 8 次)。
struct SlopeStagePlan
{
    int  numBiquads;      // 0..4
    bool has1stOrder;     // 奇数次なら true
    double biquadQs[4];   // 未使用部は 0
};

inline const SlopeStagePlan& slopeStagePlan(int slopeDbPerOct) noexcept
{
    // 係数は一度計算して static に保持（alloc 不要、lookup 定数時間）。
    //   Butterworth Q_k = 1 / (2·sin((2k-1)π/(2n))), k=1..⌊n/2⌋
    static const SlopeStagePlan s6  = { 0, true,  { 0.0,          0.0,          0.0,          0.0          } };
    static const SlopeStagePlan s12 = { 1, false, { 0.70710678,   0.0,          0.0,          0.0          } };
    static const SlopeStagePlan s18 = { 1, true,  { 1.0,          0.0,          0.0,          0.0          } };
    static const SlopeStagePlan s24 = { 2, false, { 1.30656296,   0.54119610,   0.0,          0.0          } };
    static const SlopeStagePlan s36 = { 3, false, { 1.93185165,   0.70710678,   0.51763809,   0.0          } };
    static const SlopeStagePlan s48 = { 4, false, { 2.56291545,   0.89997622,   0.60134489,   0.50979558   } };
    static const SlopeStagePlan sdefault = s12;

    switch (slopeDbPerOct)
    {
        case  6: return s6;
        case 12: return s12;
        case 18: return s18;
        case 24: return s24;
        case 36: return s36;
        case 48: return s48;
        default: return sdefault;
    }
}

} // namespace

void Equalizer::Stage::setCoefficients(const std::array<double, 6>& c) noexcept
{
    // 逆数を掛けずに割る。0 dB のバンドは b と a が同じ値なので、b0 がちょうど 1 になり素通しになる
    b0 = c[0] / c[3];
    b1 = c[1] / c[3];
    b2 = c[2] / c[3];
    a1 = c[4] / c[3];
    a2 = c[5] / c[3];
}

void Equalizer::Stage::setCoefficients(const std::array<double, 4>& c) noexcept
{
    setCoefficients({ c[0], c[1], 0.0, c[2], c[3], 0.0 });
}

void Equalizer::Stage::process(double* data, int numSamples, int channel) noexcept
{
    auto [z1, z2] = state[channel];
    for (int i = 0; i < numSamples; ++i)
    {
        const double x = data[i];
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        data[i] = y;
    }
    state[channel] = { z1, z2 };
}

void Equalizer::prepare(double sampleRate, int numChannels, int maxBlockSize) noexcept
{
    sampleRate_  = sampleRate;
    numChannels_ = juce::jlimit(1, kMaxChannels, numChannels);
    scratch_.resize(static_cast<size_t>(juce::jmax(1, maxBlockSize)));

    reset();
    for (int b = 0; b < kNumBands; ++b)
    {
        activeStageCount_[b] = 0;
        dirty_[b].store(true, std::memory_order_release);
        rebuildCoefficients(b);
    }
}

void Equalizer::reset() noexcept
{
    for (auto& band : stages_)
        for (auto& stage : band)
            stage.state = {};
}

void Equalizer::setBand(int index, const BandSpec& spec) noexcept
{
    if (index < 0 || index >= kNumBands) return;
    pending_[index] = spec;
    dirty_[index].store(true, std::memory_order_release);
}

void Equalizer::rebuildCoefficients(int b) noexcept
{
    active_[b] = pending_[b];
    const auto& s = active_[b];

    // Bell / Shelf / Notch は単一 biquad
    if (s.type == Type::Bell || s.type == Type::LowShelf
        || s.type == Type::HighShelf || s.type == Type::Notch)
    {
        stages_[b][0].setCoefficients(makeToneCoeffs(s, sampleRate_));
        activeStageCount_[b] = 1;
        return;
    }

    // HighPass / LowPass: 各 biquad 段に Butterworth の段別 Q を割り当てて maximally flat を基本形にし、
    // ユーザの gainDb は共通スケールとして各段 Q に乗算する。0 dB = Butterworth、+ で共振増。
    const auto& plan = slopeStagePlan(s.slopeDbPerOct);
    const double scale = resonanceScaleFromGainDb(s.gainDb);

    int stage = 0;
    for (int i = 0; i < plan.numBiquads; ++i, ++stage)
    {
        const double stageQ = juce::jlimit(0.1, 18.0, plan.biquadQs[i] * scale);
        stages_[b][stage].setCoefficients(makeHpLpBiquad(s.type, sampleRate_, s.freqHz, stageQ));
    }

    if (plan.has1stOrder)
    {
        stages_[b][stage].setCoefficients(makeHpLpFirstOrder(s.type, sampleRate_, s.freqHz));
        ++stage;
    }
    activeStageCount_[b] = stage;
}

void Equalizer::processBlock(juce::AudioBuffer<float>& buffer) noexcept
{
    // dirty なバンドの係数を再計算
    for (int b = 0; b < kNumBands; ++b)
    {
        bool expected = true;
        if (dirty_[b].compare_exchange_strong(expected, false,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed))
            rebuildCoefficients(b);
    }

    const int numChannels = juce::jmin(buffer.getNumChannels(), numChannels_);
    const int numSamples  = buffer.getNumSamples();
    if (numSamples <= 0 || numChannels <= 0) return;

    const bool anyOn = std::any_of(active_.begin(), active_.end(), [](const BandSpec& band) { return band.on; });
    const int maxLength = static_cast<int>(scratch_.size());
    if (! anyOn || maxLength <= 0) return;

    // prepare で伝えられた長さを超えるブロックは分けて処理する（audio thread で作業領域を広げない）
    for (int start = 0; start < numSamples; start += maxLength)
    {
        const int length = juce::jmin(maxLength, numSamples - start);
        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto* data = buffer.getWritePointer(ch, start);
            auto* wide = scratch_.data();
            std::copy(data, data + length, wide);

            for (int b = 0; b < kNumBands; ++b)
                if (active_[b].on)
                    for (int s = 0; s < activeStageCount_[b]; ++s)
                        stages_[b][s].process(wide, length, ch);

            std::transform(wide, wide + length, data, [](double x) { return static_cast<float>(x); });
        }
    }
}

} // namespace ze::dsp

JUCE_END_IGNORE_WARNINGS_GCC_LIKE
