// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>

#include <array>
#include <atomic>
#include <vector>

namespace ze::dsp {

// ===============================================================================
// ゼロレイテンシー EQ（11 バンド、最小位相 IIR カスケード）
//
// - Bell / LowShelf / HighShelf / Notch: 1 段の biquad
// - HighPass / LowPass: slope (6/12/18/24/36/48 dB/oct) に応じて
//     6  → 1st-order 1 段
//     12 → biquad 1 段
//     18 → biquad 1 段 + 1st-order 1 段
//     24 → biquad 2 段
//     36 → biquad 3 段
//     48 → biquad 4 段
//   のカスケード。各 biquad 段には次数 n の Butterworth 分解 Q (1/(2sin((2k-1)π/(2n)))) を
//   割り当て、gainDb=0 でちょうど maximally flat になるようにしてある。ユーザの
//   gainDb は Butterworth Q への乗算係数 (= 10^(gainDb/20)) として全段に共通適用され、
//   0 dB で flat、+ で共振増、- で damping 増となる。
// - 係数は setBand(...) で渡し、次の processBlock の頭で差し替える（alloc なし）。
// - 係数もフィルタの状態も double。float では低い周波数ほど（またサンプルレートが高いほど）桁が足りず、
//   192 kHz・20 Hz の +6 dB が +6.3 dB になり、-40 dBFS の誤差が出ていた。負荷はほとんど変わらない。
// - juce::dsp::IIR::Filter は使わない。ブロックの終わりに 1e-8 未満の状態を 0 にするので、低いバンドの余韻に
//   揺れが混ざり、ブロック長で音が変わる。denormal は processBlock の ScopedNoDenormals が防ぐ。
// - 全バンド OFF 時は完全スルー（厳密な 0 sample レイテンシ、ビット同一）
// ===============================================================================
class Equalizer
{
public:
    static constexpr int kNumBands = 11;
    static constexpr int kMaxChannels = 2;
    // 1 バンドあたりの最大フィルタ段数 (4 biquad + 1 first-order = 5)
    static constexpr int kMaxStages = 5;

    enum class Type
    {
        Bell      = 0,
        LowShelf  = 1,
        HighShelf = 2,
        HighPass  = 3,
        LowPass   = 4,
        Notch     = 5,
    };

    struct BandSpec
    {
        bool  on             = false;
        Type  type           = Type::Bell;
        float freqHz         = 1000.0f;
        float gainDb         = 0.0f;
        float q              = 1.0f;
        int   slopeDbPerOct  = 12;  // HP/LP のみ意味を持つ。値は 6/12/18/24/36/48 のいずれか。
    };

    void prepare(double sampleRate, int numChannels, int maxBlockSize) noexcept;
    void reset() noexcept;

    // パラメータ更新（パラメータスレッド／UI スレッドから呼んで OK）
    void setBand(int index, const BandSpec& spec) noexcept;

    // ブロック処理。全バンドが OFF なら何もしない（完全バイパス）。
    void processBlock(juce::AudioBuffer<float>& buffer) noexcept;

private:
    void rebuildCoefficients(int bandIdx) noexcept;

    double sampleRate_ = 44100.0;
    int    numChannels_ = 2;

    std::array<BandSpec, kNumBands> pending_{};
    std::array<std::atomic<bool>, kNumBands> dirty_{};
    std::array<BandSpec, kNumBands> active_{};

    // Transposed Direct Form II の biquad 1 段。係数は a0 で割ってある。1st-order も同じ器で扱う（b2=a2=0）
    struct Stage
    {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
        struct State { double z1 = 0.0, z2 = 0.0; };
        std::array<State, kMaxChannels> state{};

        void setCoefficients(const std::array<double, 6>& c) noexcept;  // b0 b1 b2 a0 a1 a2
        void setCoefficients(const std::array<double, 4>& c) noexcept;  // b0 b1 a0 a1
        void process(double* data, int numSamples, int channel) noexcept;
    };

    // per-band × per-stage。使う段数は activeStageCount_[band]
    std::array<std::array<Stage, kMaxStages>, kNumBands> stages_{};
    std::array<int, kNumBands> activeStageCount_{};

    // 1 チャンネル分の作業領域。全バンドを double のまま通し、float へ戻すのは最後の 1 回だけにする
    std::vector<double> scratch_;
};

} // namespace ze::dsp
