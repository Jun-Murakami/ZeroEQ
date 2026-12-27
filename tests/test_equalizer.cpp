// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
// EQ の周波数特性。プラグインにインパルスを通し、狙った周波数の振幅を測る。
#include "TestKit.h"
#include "ParameterIDs.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>

using namespace testkit;
using Catch::Matchers::WithinAbs;

namespace
{
enum BandType { Bell, LowShelf, HighShelf, HighPass, LowPass, Notch };

struct Band
{
    int index;
    BandType type;
    float hz, gainDb, q;
    int slopeIndex = 1;
};

void setBand(juce::AudioProcessor& p, const Band& band)
{
    setParameter(p, ze::id::bandOnID(band.index), 1.0f);
    setParameter(p, ze::id::bandTypeID(band.index), static_cast<float>(band.type));
    setParameter(p, ze::id::bandFreqID(band.index), band.hz);
    setParameter(p, ze::id::bandGainID(band.index), band.gainDb);
    setParameter(p, ze::id::bandQID(band.index), band.q);
    setParameter(p, ze::id::bandSlopeID(band.index), static_cast<float>(band.slopeIndex));
}

Buffer responseTo(std::initializer_list<Band> bands, double sampleRate = 48000.0)
{
    const auto processor = makeProcessor();
    for (int i = 0; i < ze::id::kNumBands; ++i)
        setParameter(*processor, ze::id::bandOnID(i), 0.0f);
    for (const auto& band : bands)
        setBand(*processor, band);
    return prepareAndRender(*processor, impulse(static_cast<int>(sampleRate / 2.0)), sampleRate);
}
} // namespace

TEST_CASE("A new instance does not change the sound", "[eq]")
{
    const auto processor = makeProcessor();
    const auto input = noise(-6.0, 48000);
    CHECK(identical(prepareAndRender(*processor, input, 48000.0), input));
}

TEST_CASE("Bell: the set gain at the centre, nothing far away", "[eq]")
{
    for (const double sampleRate : { 44100.0, 48000.0, 96000.0 })
        for (const float hz : { 100.0f, 1000.0f, 5000.0f })
            for (const float gainDb : { -18.0f, -6.0f, 6.0f, 18.0f })
                for (const float q : { 0.7f, 4.0f })
                {
                    INFO(sampleRate << " Hz: bell " << hz << " Hz, " << gainDb << " dB, Q " << q);
                    const auto ir = responseTo({ { 4, Bell, hz, gainDb, q } }, sampleRate);
                    CHECK_THAT(responseDb(ir, 0, sampleRate, hz), WithinAbs(gainDb, 0.05));
                    CHECK_THAT(responseDb(ir, 1, sampleRate, hz), WithinAbs(gainDb, 0.05));
                    CHECK_THAT(responseDb(ir, 0, sampleRate, hz * 100.0 < sampleRate / 2.5 ? hz * 100.0 : hz / 100.0),
                               WithinAbs(0.0, 0.1));
                }
}

// 低い周波数ほど、またサンプルレートが高いほど、係数と状態の桁数が効く。float のフィルタでは
//  192 kHz・20 Hz の +6 dB が +6.3 dB になり、-50 dBFS 前後のノイズも混ざっていた。
TEST_CASE("Low bands are exact at every sample rate", "[eq]")
{
    for (const double sampleRate : { 44100.0, 48000.0, 96000.0, 192000.0 })
        for (const float hz : { 20.0f, 30.0f, 100.0f })
            for (const float gainDb : { -12.0f, 0.1f, 6.0f })
            {
                INFO(sampleRate << " Hz: bell " << hz << " Hz, " << gainDb << " dB");
                const auto ir = responseTo({ { 4, Bell, hz, gainDb, 1.0f } }, sampleRate);
                CHECK_THAT(responseDb(ir, 0, sampleRate, hz), WithinAbs(gainDb, 0.002));
            }
}

// 音が鳴っている間も、止まったあとの余韻も、手本と同じになること。juce::dsp::IIR::Filter はブロックの終わりに
//  1e-8 未満の状態を 0 にするので、2 つの状態の片方だけが消えると余韻に揺れが混ざる。
TEST_CASE("A band adds no noise of its own", "[eq]")
{
    for (const double sampleRate : { 48000.0, 96000.0, 192000.0 })
        for (const double hz : { 20.0, 100.0 })
        {
            auto input = noise(-6.0, static_cast<int>(sampleRate) * 2);
            input.clear(static_cast<int>(sampleRate), static_cast<int>(sampleRate));
            const auto processor = makeProcessor();
            for (int i = 0; i < ze::id::kNumBands; ++i)
                setParameter(*processor, ze::id::bandOnID(i), 0.0f);
            setBand(*processor, { 4, Bell, static_cast<float>(hz), 6.0f, 1.0f });

            // 同じフィルタ（RBJ の Bell、Q = 1）を直接形 I・double で計算した手本
            const double a = std::pow(10.0, 6.0 / 40.0);
            const double w = juce::MathConstants<double>::twoPi * getParameter(*processor, ze::id::bandFreqID(4)) / sampleRate;
            const double alpha = std::sin(w) / 2.0, a0 = 1.0 + alpha / a, c = -2.0 * std::cos(w) / a0;
            const double b0 = (1.0 + alpha * a) / a0, b2 = (1.0 - alpha * a) / a0, a2 = (1.0 - alpha / a) / a0;
            Buffer expected(input);
            for (int ch = 0; ch < 2; ++ch)
            {
                double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
                for (int i = 0; i < expected.getNumSamples(); ++i)
                {
                    const double x = input.getSample(ch, i);
                    const double y = b0 * x + c * x1 + b2 * x2 - c * y1 - a2 * y2;
                    x2 = x1;
                    x1 = x;
                    y2 = y1;
                    y1 = y;
                    expected.setSample(ch, i, static_cast<float>(y));
                }
            }

            INFO(sampleRate << " Hz: bell " << hz << " Hz");
            CHECK(gainToDb(maxDifference(prepareAndRender(*processor, input, sampleRate), expected)) < -130.0);
        }
}

TEST_CASE("Shelves: full gain on their side, half at the corner, nothing on the other", "[eq]")
{
    for (const float gainDb : { -12.0f, 6.0f })
    {
        const auto low = responseTo({ { 2, LowShelf, 500.0f, gainDb, 0.707f } });
        CHECK_THAT(responseDb(low, 0, 48000.0, 20.0), WithinAbs(gainDb, 0.1));
        CHECK_THAT(responseDb(low, 0, 48000.0, 500.0), WithinAbs(gainDb / 2.0, 0.1));
        CHECK_THAT(responseDb(low, 0, 48000.0, 15000.0), WithinAbs(0.0, 0.1));

        const auto high = responseTo({ { 9, HighShelf, 500.0f, gainDb, 0.707f } });
        CHECK_THAT(responseDb(high, 0, 48000.0, 20.0), WithinAbs(0.0, 0.1));
        CHECK_THAT(responseDb(high, 0, 48000.0, 500.0), WithinAbs(gainDb / 2.0, 0.1));
        CHECK_THAT(responseDb(high, 0, 48000.0, 15000.0), WithinAbs(gainDb, 0.1));
    }
}

TEST_CASE("High and low pass follow the Butterworth curve of the chosen slope", "[eq]")
{
    const double sampleRate = 48000.0, cutoff = 1000.0;
    const int slopes[] = { 6, 12, 18, 24, 36, 48 };
    // 深く落ちたところは float の丸めが効くので、十分小さいことだけを見る
    const auto checkResponse = [](double actual, double expected)
    {
        if (expected > -60.0)
            CHECK_THAT(actual, WithinAbs(expected, 0.1));
        else
            CHECK(actual < -60.0);
    };
    const auto warp = [&](double hz) { return std::tan(juce::MathConstants<double>::pi * hz / sampleRate); };

    for (int i = 0; i < 6; ++i)
    {
        const int order = slopes[i] / 6;
        const auto hp = responseTo({ { 0, HighPass, static_cast<float>(cutoff), 0.0f, 0.707f, i } });
        const auto lp = responseTo({ { 10, LowPass, static_cast<float>(cutoff), 0.0f, 0.707f, i } });
        for (const double hz : { 250.0, 500.0, 1000.0, 2000.0, 4000.0 })
        {
            INFO(slopes[i] << " dB/oct at " << hz << " Hz");
            const double ratio = std::pow(warp(cutoff) / warp(hz), 2.0 * order);
            checkResponse(responseDb(hp, 0, sampleRate, hz), -10.0 * std::log10(1.0 + ratio));
            checkResponse(responseDb(lp, 0, sampleRate, hz), -10.0 * std::log10(1.0 + 1.0 / ratio));
        }
    }
}

TEST_CASE("Notch removes its centre and leaves the rest", "[eq]")
{
    const auto ir = responseTo({ { 5, Notch, 1000.0f, 0.0f, 4.0f } });
    CHECK(responseDb(ir, 0, 48000.0, 1000.0) < -50.0);
    CHECK_THAT(responseDb(ir, 0, 48000.0, 100.0), WithinAbs(0.0, 0.1));
    CHECK_THAT(responseDb(ir, 0, 48000.0, 10000.0), WithinAbs(0.0, 0.1));
}

TEST_CASE("Bands add up in dB", "[eq]")
{
    const Band a { 3, Bell, 400.0f, 6.0f, 1.0f }, b { 6, Bell, 1500.0f, -9.0f, 2.0f };
    const auto both = responseTo({ a, b }), onlyA = responseTo({ a }), onlyB = responseTo({ b });
    for (const double hz : { 100.0, 400.0, 800.0, 1500.0, 6000.0 })
        CHECK_THAT(responseDb(both, 0, 48000.0, hz),
                   WithinAbs(responseDb(onlyA, 0, 48000.0, hz) + responseDb(onlyB, 0, 48000.0, hz), 0.05));
}

TEST_CASE("BYPASS and all bands off leave the samples untouched", "[eq]")
{
    const auto input = noise(-3.0, 24000);

    const auto bypassed = makeProcessor();
    setBand(*bypassed, { 4, Bell, 1000.0f, 12.0f, 1.0f });
    setParameter(*bypassed, ze::id::OUTPUT_GAIN.getParamID(), 6.0f);
    setParameter(*bypassed, ze::id::BYPASS.getParamID(), 1.0f);
    CHECK(identical(prepareAndRender(*bypassed, input, 48000.0), input));

    const auto off = makeProcessor();
    for (int i = 0; i < ze::id::kNumBands; ++i)
    {
        setBand(*off, { i, Bell, 1000.0f, 12.0f, 1.0f });
        setParameter(*off, ze::id::bandOnID(i), 0.0f);
    }
    CHECK(identical(prepareAndRender(*off, input, 48000.0), input));
}

TEST_CASE("Output gain scales the output", "[eq]")
{
    for (const float gainDb : { -24.0f, -6.0f, 12.0f })
    {
        const auto processor = makeProcessor();
        setParameter(*processor, ze::id::OUTPUT_GAIN.getParamID(), gainDb);
        const auto output = prepareAndRender(*processor, sine(48000.0, 1000.0, -30.0, 48000), 48000.0);
        CHECK_THAT(toneDb(output, 0, 48000.0, 1000.0, 24000, 24000), WithinAbs(-30.0 + gainDb, 0.05));
    }
}

// ホストが prepareToPlay で伝えた長さより長いブロックを渡しても、分けて渡したときと同じ音になること
TEST_CASE("A block longer than announced gives the same result", "[eq]")
{
    const auto input = noise(-12.0, 4096);
    const auto run = [&](int blockSize)
    {
        const auto processor = makeProcessor();
        setBand(*processor, { 4, Bell, 100.0f, 6.0f, 1.0f });
        setBand(*processor, { 5, HighPass, 50.0f, 0.0f, 1.0f, 5 });
        processor->prepareToPlay(48000.0, 512);
        return render(*processor, input, blockSize);
    };
    CHECK(identical(run(4096), run(512)));
    CHECK(identical(run(1000), run(512)));
}

// 再生中に動かしたパラメータが、次のブロックから効くこと
TEST_CASE("A band moved during playback takes effect", "[eq]")
{
    const auto processor = makeProcessor();
    const auto input = sine(48000.0, 1000.0, -20.0, 48000);
    const auto before = prepareAndRender(*processor, input, 48000.0);
    setBand(*processor, { 5, Bell, 1000.0f, 9.0f, 1.0f });
    const auto after = render(*processor, input, 512);
    CHECK_THAT(toneDb(before, 0, 48000.0, 1000.0, 24000, 24000), WithinAbs(-20.0, 0.05));
    CHECK_THAT(toneDb(after, 0, 48000.0, 1000.0, 24000, 24000), WithinAbs(-11.0, 0.05));
}
