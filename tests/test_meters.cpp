// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
// ラウドネスとスペクトラムの表示値。
#include "TestKit.h"
#include "dsp/Analyzer.h"
#include "dsp/MomentaryProcessor.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace testkit;
using Catch::Matchers::WithinAbs;

namespace
{
float momentaryAfter(ze::dsp::MomentaryProcessor& meter, const Buffer& input, int blockSize = 512)
{
    for (int start = 0; start < input.getNumSamples(); start += blockSize)
    {
        const int n = std::min(blockSize, input.getNumSamples() - start);
        Buffer block(input.getNumChannels(), n);
        for (int ch = 0; ch < input.getNumChannels(); ++ch)
            block.copyFrom(ch, 0, input, ch, start, n);
        meter.processBlock(block);
    }
    return meter.getMomentaryLKFS();
}
} // namespace

// ITU-R BS.1770: 997 Hz・両チャンネル同じ正弦波なら、ピークの dBFS がそのまま LKFS になる
TEST_CASE("Momentary loudness of the BS.1770 reference tone", "[meters]")
{
    for (const double level : { -40.0, -23.0, -6.0 })
    {
        ze::dsp::MomentaryProcessor meter;
        meter.prepareToPlay(48000.0, 512);
        INFO(level << " dBFS");
        CHECK_THAT(momentaryAfter(meter, sine(48000.0, 997.0, level, 48000)), WithinAbs(level, 0.1));
    }
}

TEST_CASE("Momentary loudness follows a loud passage back down", "[meters]")
{
    ze::dsp::MomentaryProcessor meter;
    meter.prepareToPlay(48000.0, 512);
    momentaryAfter(meter, sine(48000.0, 997.0, 0.0, 48000 * 20));
    CHECK_THAT(momentaryAfter(meter, sine(48000.0, 997.0, -50.0, 48000)), WithinAbs(-50.0, 0.5));
    CHECK(momentaryAfter(meter, silence(48000)) <= -69.0f);
}

TEST_CASE("The spectrum peaks at the frequency of the tone", "[meters]")
{
    for (const double sampleRate : { 44100.0, 48000.0, 96000.0 })
        for (const double hz : { 200.0, 1000.0, 10000.0 })
        {
            ze::dsp::Analyzer analyzer;
            analyzer.prepare(sampleRate, 512);
            const auto tone = sine(sampleRate, hz, 0.0, 512 * 64);
            std::vector<float> bins(ze::dsp::Analyzer::kNumDisplayBins, -120.0f);
            for (int start = 0; start < tone.getNumSamples(); start += 512)
            {
                Buffer block(2, 512);
                for (int ch = 0; ch < 2; ++ch)
                    block.copyFrom(ch, 0, tone, ch, start, 512);
                analyzer.pushBlock(block);
                analyzer.drainAndCompute(bins.data());
            }
            const auto peak = std::distance(bins.begin(), std::max_element(bins.begin(), bins.end()));
            const double maxHz = std::min<double>(ze::dsp::Analyzer::kMaxDisplayHz, sampleRate / 2.0);
            const double peakHz = 20.0 * std::pow(maxHz / 20.0, static_cast<double>(peak) / (bins.size() - 1));
            INFO(sampleRate << " Hz, tone " << hz << " Hz, peak at " << peakHz << " Hz");
            CHECK(std::abs(std::log2(peakHz / hz)) < 0.1);
        }
}
