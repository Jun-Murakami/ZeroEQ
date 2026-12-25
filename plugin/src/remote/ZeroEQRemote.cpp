// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#include "ZeroEQRemote.h"

#include "../ParameterIDs.h"
#include "../PluginProcessor.h"
#include "Version.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>

namespace ze::remote
{
    namespace
    {
        // Spectrum256（FrameType 2）は Pre / Post 各 256 バイト固定
        constexpr uint32_t kSpectrumBins = 256;
        // Analyzer の表示ビン数がそのまま 256 なので、リサンプルせずに 1 対 1 で詰める。
        //  Analyzer::kNumDisplayBins を変えたら、ここで 256 へリサンプルすること。
        static_assert(ZeroEQAudioProcessor::kSpectrumBins == static_cast<int>(kSpectrumBins),
                      "Spectrum256 expects 256 display bins: resample here if the Analyzer changes");

        const std::vector<std::string>& levelFields()
        {
            static const std::vector<std::string> fields = {
                "inPeakL", "inPeakR", "outPeakL", "outPeakR",
                "inRmsL",  "inRmsR",  "outRmsL",  "outRmsR",
                "inMomentary", "outMomentary",
            };
            return fields;
        }

        float toDb(float linear)
        {
            return juce::Decibels::gainToDecibels(linear, -60.0f);
        }

        void spectrumToBytes(const ZeroEQAudioProcessor::SpectrumFrame& db, uint8_t* out)
        {
            for (size_t i = 0; i < kSpectrumBins; ++i)
                out[i] = jmremote::spectrumDbToByte(db[i]);
        }

        std::vector<std::string> exposedParamIds()
        {
            std::vector<std::string> ids = {
                ze::id::BYPASS.getParamID().toStdString(),
                ze::id::OUTPUT_GAIN.getParamID().toStdString(),
                ze::id::ANALYZER_MODE.getParamID().toStdString(),
                ze::id::EQ_DB_RANGE.getParamID().toStdString(),
            };
            for (int i = 0; i < ze::id::kNumBands; ++i)
            {
                ids.push_back(ze::id::bandOnID(i).toStdString());
                ids.push_back(ze::id::bandFreqID(i).toStdString());
                ids.push_back(ze::id::bandGainID(i).toStdString());
                ids.push_back(ze::id::bandQID(i).toStdString());
                ids.push_back(ze::id::bandSlopeID(i).toStdString());
            }
            return ids;
        }

        // 実値で設定する（ホストにはつまみを 1 回動かしたのと同じに見える）。値が変わらないものは触らない
        void setParameterValue(juce::AudioProcessorValueTreeState& apvts, const juce::String& paramId, float value)
        {
            auto* param = apvts.getParameter(paramId);
            if (param == nullptr)
                return;
            const float normalised = param->convertTo0to1(value);
            if (std::abs(param->getValue() - normalised) < 1.0e-6f)
                return;
            param->beginChangeGesture();
            param->setValueNotifyingHost(normalised);
            param->endChangeGesture();
        }

        // プラグイン画面の Reset All（webui App.tsx resetAllBands）と同じ: 全 11 バンドの ON / FREQ / GAIN / Q /
        //  SLOPE を既定値に戻す。TYPE はバンドごとに固定なので触らない。メッセージスレッドで呼ぶ。
        void resetAllBands(juce::AudioProcessorValueTreeState& apvts)
        {
            jassert(juce::MessageManager::existsAndIsCurrentThread());
            for (int i = 0; i < ze::id::kNumBands; ++i)
            {
                const auto def = ze::id::defaultFor(i);
                setParameterValue(apvts, ze::id::bandOnID(i), def.on ? 1.0f : 0.0f);
                setParameterValue(apvts, ze::id::bandFreqID(i), def.freqHz);
                setParameterValue(apvts, ze::id::bandGainID(i), 0.0f);
                setParameterValue(apvts, ze::id::bandQID(i), def.q);
                setParameterValue(apvts, ze::id::bandSlopeID(i), static_cast<float>(def.slopeIdx));
            }
        }

        // スマホへ最後に送ったスペクトラムの世代と ANALYZER_MODE（メッセージスレッド専用）
        struct SpectrumReadState
        {
            juce::uint32 preGeneration = 0;
            juce::uint32 postGeneration = 0;
            int analyzerMode = -1;
        };
    }

    jmremote::JuceRemoteSession::Product makeProduct(ZeroEQAudioProcessor& processor)
    {
        jmremote::JuceRemoteSession::Product product;
        product.pluginType = "zeroeq";
        product.pluginName = ZEROEQ_PRODUCT_NAME;
        product.pluginVersion = ZEROEQ_VERSION_STRING;
        product.exposedParamIds = exposedParamIds();
        product.meterLayout.levelFields = levelFields();
        product.meterLayout.spectrumBins = kSpectrumBins;

        auto spectrumState = std::make_shared<SpectrumReadState>();

        // メーターを送っている間だけ、Editor と同じ共有スナップショット（メーターとスペクトラム）を動かす
        product.onMeterSubscription = [&processor, spectrumState](bool streaming)
        {
            if (streaming)
            {
                processor.acquireMeterSnapshot();
                processor.acquireSpectrumSnapshot();
                // 受信を始める前のフレームは送らない（次の新しいフレームから。Editor と同じ）
                spectrumState->preGeneration = processor.getPreSpectrumGeneration();
                spectrumState->postGeneration = processor.getPostSpectrumGeneration();
                spectrumState->analyzerMode = processor.getAnalyzerMode();
            }
            else
            {
                processor.releaseSpectrumSnapshot();
                processor.releaseMeterSnapshot();
            }
        };

        product.readMeters = [&processor](std::vector<float>& levels)
        {
            if (levels.size() < levelFields().size())
                return;
            const auto s = processor.getMeterSnapshot();
            const float values[] = {
                toDb(s.inPeakL), toDb(s.inPeakR), toDb(s.outPeakL), toDb(s.outPeakR),
                toDb(s.inRmsL),  toDb(s.inRmsR),  toDb(s.outRmsL),  toDb(s.outRmsR),
                processor.inputMomentary.getMomentaryLKFS(), processor.outputMomentary.getMomentaryLKFS(),
            };
            std::copy(std::begin(values), std::end(values), levels.begin());
        };

        // 新しいフレーム（Pre / Post どちらか）か ANALYZER_MODE の変化があったときだけ送る。
        //  モードの変化でも送るのは、表示しなくなった側（Off なら両方）をスマホ側で消すため。
        product.readSpectrum = [&processor, spectrumState](std::vector<uint8_t>& bins)
        {
            if (bins.size() < 2 * static_cast<size_t>(kSpectrumBins))
                return false;
            const auto preGeneration = processor.getPreSpectrumGeneration();
            const auto postGeneration = processor.getPostSpectrumGeneration();
            const int mode = processor.getAnalyzerMode();
            if (preGeneration == spectrumState->preGeneration && postGeneration == spectrumState->postGeneration
                && mode == spectrumState->analyzerMode)
                return false;
            spectrumState->preGeneration = preGeneration;
            spectrumState->postGeneration = postGeneration;
            spectrumState->analyzerMode = mode;

            const bool showPre = mode == 1 || mode == 3;
            const bool showPost = mode == 2 || mode == 3;
            auto* pre = bins.data();
            auto* post = bins.data() + kSpectrumBins;
            if (showPre)
                spectrumToBytes(processor.getPreSpectrum(), pre);
            else
                std::fill(pre, pre + kSpectrumBins, uint8_t{ 0 });
            if (showPost)
                spectrumToBytes(processor.getPostSpectrum(), post);
            else
                std::fill(post, post + kSpectrumBins, uint8_t{ 0 });
            return true;
        };

        product.commandHandler = [&processor](const std::string& command, const std::string& argsJson,
                                              std::string& outDataJson, std::string& outError)
        {
            juce::ignoreUnused(argsJson); // zeroeq.resetAll は引数なし（ハブが {} 以外を弾く）
            if (command == "zeroeq.resetAll")
            {
                resetAllBands(processor.getState());
                outDataJson = "{}";
                return true;
            }
            outError = "COMMAND_FORBIDDEN";
            return false;
        };
        return product;
    }
}
