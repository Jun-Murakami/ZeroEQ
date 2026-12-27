// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "Version.h"
#include "util/DiagnosticLog.h"

#include <cmath>
#include <algorithm>
#include <memory>
#include <vector>

namespace {
    inline void atomicMaxFloat(std::atomic<float>& slot, float candidate) noexcept
    {
        float prev = slot.load(std::memory_order_relaxed);
        while (candidate > prev &&
               !slot.compare_exchange_weak(prev, candidate,
                                           std::memory_order_acq_rel,
                                           std::memory_order_relaxed))
        { /* retry */ }
    }

    inline float sanitizeFinite(float v, float fallback = 0.0f) noexcept
    {
        return std::isfinite(v) ? v : fallback;
    }

    inline float clampFinite(float v, float lo, float hi, float fallback) noexcept
    {
        return juce::jlimit(lo, hi, sanitizeFinite(v, fallback));
    }

    inline void sanitizeBufferFinite(juce::AudioBuffer<float>& buffer, int numChannels, int numSamples) noexcept
    {
        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto* data = buffer.getWritePointer(ch);
            for (int i = 0; i < numSamples; ++i)
                if (! std::isfinite(data[i]))
                    data[i] = 0.0f;
        }
    }

    juce::NormalisableRange<float> makeLogRange(float start, float end, float interval = 0.0f)
    {
        return juce::NormalisableRange<float>(
            start, end,
            [](float a, float b, float t)  { return a * std::pow(b / a, t); },
            [](float a, float b, float v)  { return std::log(v / a) / std::log(b / a); },
            [interval](float a, float b, float v)
            {
                v = juce::jlimit(a, b, v);
                if (interval > 0.0f)
                    v = a * std::pow(b / a, std::round(std::log(v / a) / std::log(b / a) / interval) * interval);
                return v;
            });
    }

} // anonymous namespace

ZeroEQAudioProcessor::ZeroEQAudioProcessor()
    : AudioProcessor(BusesProperties()
                         .withInput ("Input",  juce::AudioChannelSet::stereo(), true)
                         .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      parameters(*this, nullptr, juce::Identifier("ZeroEQ"), createParameterLayout())
{
    // WebView 起動診断ログ + Linux 描画/起動緩和策（エディタ生成より前に実行）
    wvdiag::DiagnosticLog::install(ZEROEQ_PRODUCT_NAME, ZEROEQ_VERSION_STRING);

#if ZEROEQ_ENABLE_REMOTE
    // 作るだけでは通信しない。読み込みから 1.5 秒たってから JmRemote Hub を探し、見つけたらつなぐ
    //  （プラグインスキャンで一瞬だけ作られるインスタンスはつながらない）。
    remote = std::make_unique<jmremote::JuceRemoteSession>(*this, parameters, ze::remote::makeProduct(*this));
#endif
}

ZeroEQAudioProcessor::~ZeroEQAudioProcessor()
{
#if ZEROEQ_ENABLE_REMOTE
    // 通信スレッドを止め、スマホのメーター受信分の acquire を返してもらう（他のメンバーが消える前に）
    remote.reset();
#endif
    snapshotTimer.stopTimer();
}

void ZeroEQAudioProcessor::acquireMeterSnapshot()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    ++meterSnapshotUsers;
    updateSnapshotTimer();
}

void ZeroEQAudioProcessor::releaseMeterSnapshot()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (meterSnapshotUsers > 0)
        --meterSnapshotUsers;
    updateSnapshotTimer();
}

void ZeroEQAudioProcessor::acquireSpectrumSnapshot()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    ++spectrumSnapshotUsers;
    updateSnapshotTimer();
}

void ZeroEQAudioProcessor::releaseSpectrumSnapshot()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (spectrumSnapshotUsers > 0)
        --spectrumSnapshotUsers;
    updateSnapshotTimer();
}

void ZeroEQAudioProcessor::updateSnapshotTimer()
{
    const bool needed = meterSnapshotUsers > 0 || spectrumSnapshotUsers > 0;
    if (needed && ! snapshotTimer.isTimerRunning())
        snapshotTimer.startTimerHz(60);
    else if (! needed && snapshotTimer.isTimerRunning())
        snapshotTimer.stopTimer();
}

void ZeroEQAudioProcessor::updateSnapshots()
{
    if (meterSnapshotUsers > 0)
        updateMeterSnapshot();
    if (spectrumSnapshotUsers > 0)
        updateSpectrumSnapshot();
}

ZeroEQAudioProcessor::MeterSnapshot ZeroEQAudioProcessor::getMeterSnapshot() const noexcept
{
    MeterSnapshot s;
    s.inPeakL = snapInPeakL.load(std::memory_order_acquire);
    s.inPeakR = snapInPeakR.load(std::memory_order_acquire);
    s.outPeakL = snapOutPeakL.load(std::memory_order_acquire);
    s.outPeakR = snapOutPeakR.load(std::memory_order_acquire);
    s.inRmsL = snapInRmsL.load(std::memory_order_acquire);
    s.inRmsR = snapInRmsR.load(std::memory_order_acquire);
    s.outRmsL = snapOutRmsL.load(std::memory_order_acquire);
    s.outRmsR = snapOutRmsR.load(std::memory_order_acquire);
    return s;
}

void ZeroEQAudioProcessor::updateMeterSnapshot()
{
    // ここが区間最大の唯一の読み手（以前は Editor の timerCallback が読んでいた。係数も同じ）。
    //  30Hz の 0.93 を per-second 保持率換算すると 0.93^30 ≈ 0.113。
    //  60Hz 同等にするには x^60 = 0.113 → x ≈ 0.965（約 20 dB/sec のリリース）。
    //  processBlock が atomicMaxFloat で突き上げ、ここで毎フレーム係数を掛けて戻す。
    constexpr float kPeakDecay = 0.965f;
    constexpr float kRmsDecay  = 0.965f;

    auto readAndDecayMax = [](std::atomic<float>& slot, float decay) noexcept
    {
        float cur = slot.load(std::memory_order_relaxed);
        float next = cur * decay;
        while (! slot.compare_exchange_weak(cur, next,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed))
            next = cur * decay;
        return cur;
    };

    snapInPeakL.store(readAndDecayMax(inPeakAccumL, kPeakDecay), std::memory_order_release);
    snapInPeakR.store(readAndDecayMax(inPeakAccumR, kPeakDecay), std::memory_order_release);
    snapOutPeakL.store(readAndDecayMax(outPeakAccumL, kPeakDecay), std::memory_order_release);
    snapOutPeakR.store(readAndDecayMax(outPeakAccumR, kPeakDecay), std::memory_order_release);
    snapInRmsL.store(readAndDecayMax(inRmsAccumL, kRmsDecay), std::memory_order_release);
    snapInRmsR.store(readAndDecayMax(inRmsAccumR, kRmsDecay), std::memory_order_release);
    snapOutRmsL.store(readAndDecayMax(outRmsAccumL, kRmsDecay), std::memory_order_release);
    snapOutRmsR.store(readAndDecayMax(outRmsAccumR, kRmsDecay), std::memory_order_release);
}

void ZeroEQAudioProcessor::updateSpectrumSnapshot()
{
    // ここがアナライザの唯一の読み手。新しいフレームができた側だけ配列を書き換えて世代を進める
    //  （Pre / Post は ANALYZER_MODE に応じて processBlock が積んだ側だけフレームができる）。
    if (preAnalyzer.drainAndCompute(preSpectrum.data()))
        ++preSpectrumGeneration;
    if (postAnalyzer.drainAndCompute(postSpectrum.data()))
        ++postSpectrumGeneration;
}

int ZeroEQAudioProcessor::getAnalyzerMode() const noexcept
{
    const auto* raw = parameters.getRawParameterValue(ze::id::ANALYZER_MODE.getParamID());
    return raw != nullptr ? juce::jlimit(0, 3, static_cast<int>(raw->load() + 0.5f)) : 0;
}

juce::AudioProcessorValueTreeState::ParameterLayout ZeroEQAudioProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    // グローバル
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        ze::id::BYPASS, "Bypass", false));

    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        ze::id::OUTPUT_GAIN, "Output Gain",
        juce::NormalisableRange<float>(-24.0f, 24.0f, 0.1f), 0.0f,
        juce::AudioParameterFloatAttributes().withLabel("dB")));

    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        ze::id::ANALYZER_MODE, "Analyzer",
        juce::StringArray{ "Off", "Pre", "Post", "Pre+Post" }, 3)); // Pre+Post: EQ 前後のゴースト比較表示

    // UI 状態用 bool。DAW のオートメーション対象に出さないよう meta=true / automatable=false を指定。
    // APVTS の state ValueTree に含まれるためセッションの保存/復元で永続化される。
    params.push_back(std::make_unique<juce::AudioParameterBool>(
        ze::id::BOTTOM_PANEL_OPEN, "Bottom Panel Open", true,
        juce::AudioParameterBoolAttributes().withMeta(true).withAutomatable(false)));

    // EQ エディタ縦軸の ±dB レンジ。DSP には関与しない純粋な表示状態だが、
    // BOTTOM_PANEL_OPEN 同様 meta=true / 非 automatable な choice として APVTS に保持し永続化する。
    params.push_back(std::make_unique<juce::AudioParameterChoice>(
        ze::id::EQ_DB_RANGE, "EQ dB Range",
        juce::StringArray{ "+/-3 dB", "+/-6 dB", "+/-12 dB", "+/-24 dB", "+/-32 dB" }, 2, // 既定 ±12
        juce::AudioParameterChoiceAttributes().withMeta(true).withAutomatable(false)));

    // バンド（11 本固定配置。デフォルト type / freq / Q は ze::id::defaultFor(i) に集約）
    const juce::StringArray bandTypeNames{ "Bell", "LowShelf", "HighShelf", "HighPass", "LowPass", "Notch" };

    for (int i = 0; i < ze::id::kNumBands; ++i)
    {
        const auto def = ze::id::defaultFor(i);
        const juce::String label = "Band " + juce::String(i + 1);

        params.push_back(std::make_unique<juce::AudioParameterBool>(
            ze::id::bandOnID(i),   label + " On",   def.on));

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            ze::id::bandTypeID(i), label + " Type", bandTypeNames, def.typeIdx));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            ze::id::bandFreqID(i), label + " Freq",
            makeLogRange(20.0f, 20000.0f), def.freqHz,
            juce::AudioParameterFloatAttributes().withLabel("Hz")));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            ze::id::bandGainID(i), label + " Gain",
            juce::NormalisableRange<float>(-32.0f, 32.0f, 0.1f), 0.0f,
            juce::AudioParameterFloatAttributes().withLabel("dB")));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            ze::id::bandQID(i),    label + " Q",
            makeLogRange(0.1f, 18.0f), def.q));

        // HP/LP 用スロープ (choice 0..5 = 6/12/18/24/36/48 dB/oct)。他タイプでは未使用だが保存用に全バンド作成。
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            ze::id::bandSlopeID(i), label + " Slope",
            juce::StringArray{ "6 dB/oct", "12 dB/oct", "18 dB/oct", "24 dB/oct", "36 dB/oct", "48 dB/oct" },
            def.slopeIdx));
    }

    return { params.begin(), params.end() };
}

const juce::String ZeroEQAudioProcessor::getName() const { return JucePlugin_Name; }
bool ZeroEQAudioProcessor::acceptsMidi() const           { return false; }
bool ZeroEQAudioProcessor::producesMidi() const          { return false; }
bool ZeroEQAudioProcessor::isMidiEffect() const          { return false; }
double ZeroEQAudioProcessor::getTailLengthSeconds() const{ return 0.0; }

int ZeroEQAudioProcessor::getNumPrograms() { return 1; }
int ZeroEQAudioProcessor::getCurrentProgram() { return 0; }
void ZeroEQAudioProcessor::setCurrentProgram(int) {}
const juce::String ZeroEQAudioProcessor::getProgramName(int) { return {}; }
void ZeroEQAudioProcessor::changeProgramName(int, const juce::String&) {}

juce::AudioProcessorParameter* ZeroEQAudioProcessor::getBypassParameter() const
{
    // LV2 では DAW のバイパスが別の口（lv2:enabled）で届き、ここで返したパラメータは毎ブロック上書きされて
    //  スマホから切り替えられない。返さなければ、DAW のバイパスは JUCE が、スマホのバイパスは processBlock が扱う
    if (wrapperType == wrapperType_LV2)
        return nullptr;
    return parameters.getParameter(ze::id::BYPASS.getParamID());
}

void ZeroEQAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    const int numCh = juce::jmax(1, getTotalNumOutputChannels());
    equalizer.prepare(sampleRate, numCh, samplesPerBlock);
    bypassSwitch.prepare(sampleRate, getMainBusNumOutputChannels(), samplesPerBlock,
                         parameters.getRawParameterValue(ze::id::BYPASS.getParamID())->load() > 0.5f);
    pullBandParamsIntoDSP();

    inputMomentary.prepareToPlay(sampleRate, samplesPerBlock);
    outputMomentary.prepareToPlay(sampleRate, samplesPerBlock);

    preAnalyzer.prepare(sampleRate, samplesPerBlock);
    postAnalyzer.prepare(sampleRate, samplesPerBlock);
}

void ZeroEQAudioProcessor::releaseResources()
{
    equalizer.reset();
    inputMomentary.reset();
    outputMomentary.reset();
    preAnalyzer.reset();
    postAnalyzer.reset();
}

bool ZeroEQAudioProcessor::isBusesLayoutSupported(const juce::AudioProcessor::BusesLayout& layouts) const
{
    const auto& mainIn  = layouts.getMainInputChannelSet();
    const auto& mainOut = layouts.getMainOutputChannelSet();
    if (mainIn.isDisabled() || mainOut.isDisabled()) return false;
    if (mainIn != mainOut) return false;
    return mainOut == juce::AudioChannelSet::mono()
        || mainOut == juce::AudioChannelSet::stereo();
}

void ZeroEQAudioProcessor::pullBandParamsIntoDSP() noexcept
{
    for (int i = 0; i < ze::id::kNumBands; ++i)
    {
        ze::dsp::Equalizer::BandSpec spec;
        if (auto* p = parameters.getRawParameterValue(ze::id::bandOnID(i)))    spec.on     = p->load() > 0.5f;
        if (auto* p = parameters.getRawParameterValue(ze::id::bandTypeID(i)))  spec.type   = static_cast<ze::dsp::Equalizer::Type>(juce::jlimit(0, 5, static_cast<int>(p->load() + 0.5f)));
        if (auto* p = parameters.getRawParameterValue(ze::id::bandFreqID(i)))  spec.freqHz = clampFinite(p->load(), 20.0f, 20000.0f, 1000.0f);
        if (auto* p = parameters.getRawParameterValue(ze::id::bandGainID(i)))  spec.gainDb = clampFinite(p->load(), -32.0f, 32.0f,     0.0f);
        if (auto* p = parameters.getRawParameterValue(ze::id::bandQID(i)))     spec.q      = clampFinite(p->load(), 0.1f, 18.0f,       1.0f);
        if (auto* p = parameters.getRawParameterValue(ze::id::bandSlopeID(i)))
            spec.slopeDbPerOct = ze::id::slopeIdxToDbPerOct(juce::jlimit(0, 5, static_cast<int>(p->load() + 0.5f)));
        equalizer.setBand(i, spec);
    }
}

void ZeroEQAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& /*midi*/)
{
    juce::ScopedNoDenormals noDenormals;

    const int numChannels = buffer.getNumChannels();
    const int numSamples  = buffer.getNumSamples();
    if (numSamples <= 0 || numChannels <= 0) return;

    sanitizeBufferFinite(buffer, numChannels, numSamples);

    // --- パラメータ ---
    const bool  bypass    = parameters.getRawParameterValue(ze::id::BYPASS.getParamID())->load() > 0.5f;
    const float outGainDb = clampFinite(parameters.getRawParameterValue(ze::id::OUTPUT_GAIN.getParamID())->load(), -24.0f, 24.0f, 0.0f);
    const int   anaMode   = juce::jlimit(0, 3, static_cast<int>(parameters.getRawParameterValue(ze::id::ANALYZER_MODE.getParamID())->load() + 0.5f));

    pullBandParamsIntoDSP();
    bypassSwitch.captureInput(buffer, getMainBusNumInputChannels(), bypass);

    // --- 入力メータ + Pre アナライザ ---
    {
        auto* l = buffer.getReadPointer(0);
        auto* r = buffer.getReadPointer(std::min(1, numChannels - 1));
        float peakL = 0.0f, peakR = 0.0f, sqL = 0.0f, sqR = 0.0f;
        for (int i = 0; i < numSamples; ++i)
        {
            const float al = std::abs(l[i]);
            const float ar = std::abs(r[i]);
            peakL = std::max(peakL, al);
            peakR = std::max(peakR, ar);
            sqL += l[i] * l[i];
            sqR += r[i] * r[i];
        }
        atomicMaxFloat(inPeakAccumL, peakL);
        atomicMaxFloat(inPeakAccumR, peakR);
        const float invN = 1.0f / static_cast<float>(numSamples);
        atomicMaxFloat(inRmsAccumL, std::sqrt(sqL * invN));
        atomicMaxFloat(inRmsAccumR, std::sqrt(sqR * invN));
    }
    inputMomentary.processBlock(buffer);
    if (anaMode == 1 || anaMode == 3)
        preAnalyzer.pushBlock(buffer);

    // --- EQ 本体 ---
    equalizer.processBlock(buffer);

    // --- 出力ゲイン ---
    const float outGainLin = std::pow(10.0f, outGainDb / 20.0f);
    if (std::abs(outGainLin - 1.0f) > 1.0e-6f)
    {
        for (int ch = 0; ch < numChannels; ++ch)
            buffer.applyGain(ch, 0, numSamples, outGainLin);
    }

    bypassSwitch.apply(buffer);

    // --- 出力メータ + Post アナライザ ---
    {
        auto* l = buffer.getReadPointer(0);
        auto* r = buffer.getReadPointer(std::min(1, numChannels - 1));
        float peakL = 0.0f, peakR = 0.0f, sqL = 0.0f, sqR = 0.0f;
        for (int i = 0; i < numSamples; ++i)
        {
            const float al = std::abs(l[i]);
            const float ar = std::abs(r[i]);
            peakL = std::max(peakL, al);
            peakR = std::max(peakR, ar);
            sqL += l[i] * l[i];
            sqR += r[i] * r[i];
        }
        atomicMaxFloat(outPeakAccumL, peakL);
        atomicMaxFloat(outPeakAccumR, peakR);
        const float invN = 1.0f / static_cast<float>(numSamples);
        atomicMaxFloat(outRmsAccumL, std::sqrt(sqL * invN));
        atomicMaxFloat(outRmsAccumR, std::sqrt(sqR * invN));
    }
    outputMomentary.processBlock(buffer);
    if (anaMode == 2 || anaMode == 3)
        postAnalyzer.pushBlock(buffer);
}

bool ZeroEQAudioProcessor::hasEditor() const { return true; }

juce::AudioProcessorEditor* ZeroEQAudioProcessor::createEditor()
{
    return new ZeroEQAudioProcessorEditor(*this);
}

void ZeroEQAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = parameters.copyState();
#if ZEROEQ_ENABLE_REMOTE
    // スマホリモートのインスタンス ID と「利用者が OFF にした」を子ノード "Remote" に保存する
    remote->saveTo(state);
#endif
    if (auto xml = state.createXml())
        copyXmlToBinary(*xml, destData);
}

void ZeroEQAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary(data, sizeInBytes))
    {
        if (xml->hasTagName(parameters.state.getType()))
        {
            auto state = juce::ValueTree::fromXml(*xml);
#if ZEROEQ_ENABLE_REMOTE
            remote->restoreFrom(state);
#endif
            // "Remote" はパラメータではないので APVTS の状態には入れない
            state.removeChild(state.getChildWithName("Remote"), nullptr);
            parameters.replaceState(state);
        }
    }
}

void ZeroEQAudioProcessor::updateTrackProperties(const TrackProperties& properties)
{
#if ZEROEQ_ENABLE_REMOTE
    // DAW のトラック名と色をスマホの一覧に出す
    remote->setTrackProperties(properties);
#else
    juce::ignoreUnused(properties);
#endif
}

ZeroEQAudioProcessor::RemoteInfo ZeroEQAudioProcessor::getRemoteInfo() const
{
    RemoteInfo info;
#if ZEROEQ_ENABLE_REMOTE
    const auto session = remote->info();
    info.available = true;
    info.enabled = session.enabled;
    info.running = session.running;
    info.connected = session.connected;
    info.status = juce::String(session.status);
#endif
    return info;
}

void ZeroEQAudioProcessor::setRemoteEnabled(bool enabled)
{
#if ZEROEQ_ENABLE_REMOTE
    remote->setUserEnabled(enabled);
#else
    juce::ignoreUnused(enabled);
#endif
}

#if ZEROEQ_ENABLE_REMOTE
juce::VST3ClientExtensions* ZeroEQAudioProcessor::getVST3ClientExtensions()
{
    return remote->vst3ClientExtensions();
}
#endif

bool ZeroEQAudioProcessor::consumeRemoteIdentifyRequest()
{
#if ZEROEQ_ENABLE_REMOTE
    return remote->consumeIdentifyRequest();
#else
    return false;
#endif
}

bool ZeroEQAudioProcessor::isRemoteHubRunning() const
{
#if ZEROEQ_ENABLE_REMOTE
    return jmremote::JuceRemoteSession::isHubRunning();
#else
    return false;
#endif
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new ZeroEQAudioProcessor();
}
