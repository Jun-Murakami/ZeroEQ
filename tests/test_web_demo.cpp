// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
// Web デモの DSP（wasm/src、JUCE を使わない移植）がプラグインと同じ音を出すこと。
#include "TestKit.h"
#include "ParameterIDs.h"
#include "dsp_engine.h"

#include <catch2/catch_test_macros.hpp>

#include <vector>

using namespace testkit;

TEST_CASE("The web demo sounds like the plugin", "[web-demo]")
{
    const double sampleRate = 48000.0;
    const int numSamples = 48000;
    const auto input = noise(-12.0, numSamples);

    for (int seed = 1; seed <= 25; ++seed)
    {
        const auto processor = makeProcessor();
        ze_wasm::DspEngine demo;
        demo.prepare(sampleRate, 128);

        juce::Random random(seed);
        const auto pick = [&](const juce::String& id)
        {
            auto& p = parameter(*processor, id);
            p.setValueNotifyingHost(random.nextFloat());
            return getParameter(*processor, id);
        };
        for (int band = 0; band < ze::id::kNumBands; ++band)
        {
            demo.setBandOn(band, pick(ze::id::bandOnID(band)) > 0.5f);
            demo.setBandType(band, juce::roundToInt(pick(ze::id::bandTypeID(band))));
            demo.setBandFreqHz(band, pick(ze::id::bandFreqID(band)));
            // 極端な設定が重なると出力が大きくなり、float の丸めの差も大きくなるので控えめにする
            setParameter(*processor, ze::id::bandGainID(band), random.nextFloat() * 12.0f - 6.0f);
            demo.setBandGainDb(band, getParameter(*processor, ze::id::bandGainID(band)));
            setParameter(*processor, ze::id::bandQID(band), 0.3f + random.nextFloat() * 3.0f);
            demo.setBandQ(band, getParameter(*processor, ze::id::bandQID(band)));
            demo.setBandSlopeDb(band, ze::id::slopeIdxToDbPerOct(juce::roundToInt(pick(ze::id::bandSlopeID(band)))));
        }
        setParameter(*processor, ze::id::OUTPUT_GAIN.getParamID(), -3.0f);
        demo.setOutputGainDb(-3.0f);

        demo.loadSource(input.getReadPointer(0), input.getReadPointer(1), numSamples, sampleRate);
        demo.setPlaying(true);
        Buffer fromDemo(2, numSamples);
        for (int start = 0; start < numSamples; start += 128)
            demo.processBlock(fromDemo.getWritePointer(0, start), fromDemo.getWritePointer(1, start),
                              std::min(128, numSamples - start));

        INFO("seed " << seed);
        CHECK(maxDifference(prepareAndRender(*processor, input, sampleRate), fromDemo) < 1.0e-3);
    }
}
