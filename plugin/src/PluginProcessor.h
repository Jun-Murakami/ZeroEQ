// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_core/juce_core.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <atomic>
#include <memory>

#include "ParameterIDs.h"
#include "dsp/Equalizer.h"
#include "dsp/Analyzer.h"
#include "dsp/MomentaryProcessor.h"
#include "util/BypassSwitch.h"

#if ZEROEQ_ENABLE_REMOTE
 #include "remote/ZeroEQRemote.h"
#endif

class ZeroEQAudioProcessor : public juce::AudioProcessor
{
public:
    ZeroEQAudioProcessor();
    ~ZeroEQAudioProcessor() override;

    const juce::String getName() const override;
    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported(const juce::AudioProcessor::BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    bool hasEditor() const override;
    juce::AudioProcessorEditor* createEditor() override;

    double getTailLengthSeconds() const override;
    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram(int) override;
    const juce::String getProgramName(int) override;
    void changeProgramName(int, const juce::String&) override;
    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;
    void updateTrackProperties(const TrackProperties& properties) override;
    // DAW のバイパスとスマホのバイパスボタンが、同じ BYPASS パラメータを動かすようにする
    juce::AudioProcessorParameter* getBypassParameter() const override;

    juce::AudioProcessorValueTreeState& getState() { return parameters; }

    // ================= メーター蓄積（audio → UI）=================
    //  Peak/RMS は 区間最大を compare_exchange_weak で積み上げ、共有スナップショットのタイマで読み取り → 減衰。
    //  Momentary LKFS は MomentaryProcessor が内部で 400ms 窓を維持する。
    std::atomic<float> inPeakAccumL { 0.0f };
    std::atomic<float> inPeakAccumR { 0.0f };
    std::atomic<float> outPeakAccumL{ 0.0f };
    std::atomic<float> outPeakAccumR{ 0.0f };

    std::atomic<float> inRmsAccumL { 0.0f };
    std::atomic<float> inRmsAccumR { 0.0f };
    std::atomic<float> outRmsAccumL{ 0.0f };
    std::atomic<float> outRmsAccumR{ 0.0f };

    ze::dsp::MomentaryProcessor inputMomentary;
    ze::dsp::MomentaryProcessor outputMomentary;

    // ================= アナライザ（Pre / Post）=================
    //  audio thread: pre/post の両方に pushBlock()。
    //  message thread: 共有スペクトラムスナップショットのタイマだけが drainAndCompute() で dB 配列を取得する
    //  （Editor / スマホリモートは直接呼ばない。下の acquireSpectrumSnapshot 参照）。
    ze::dsp::Analyzer preAnalyzer;
    ze::dsp::Analyzer postAnalyzer;

    // ================= 共有メータースナップショット =================
    //  inPeakAccum* / inRmsAccum* は「読むたびに減衰を進める」区間最大なので、
    //  読み手（Editor とスマホリモート）が増えても減衰の速さが変わらないよう、Processor の 60Hz
    //  タイマーだけが読み、結果を全員で共有する。タイマーは読み手がいる間だけ動く
    //  （acquire / release の参照カウント。メッセージスレッドから呼ぶ）。値はリニア。
    struct MeterSnapshot
    {
        float inPeakL = 0.0f, inPeakR = 0.0f, outPeakL = 0.0f, outPeakR = 0.0f;
        float inRmsL = 0.0f, inRmsR = 0.0f, outRmsL = 0.0f, outRmsR = 0.0f;
    };
    void acquireMeterSnapshot();
    void releaseMeterSnapshot();
    MeterSnapshot getMeterSnapshot() const noexcept;

    // ================= 共有スペクトラムスナップショット =================
    //  Analyzer::drainAndCompute はリングを読み進める（フレームを消費する）ので、読み手が 2 つになると
    //  フレームを取り合ってしまう。メーターと同じ 60Hz タイマー（以前 Editor が drain していたのと同じ
    //  レート。Analyzer のスムージング係数はこの呼び出しレート前提）で Pre / Post を drain して保持し、
    //  新しいフレームごとに世代番号を進める。読み手は世代が変わったときだけ読む。
    //  acquire / release と下の getter はすべてメッセージスレッド専用（タイマーも同じスレッド）。
    static constexpr int kSpectrumBins = ze::dsp::Analyzer::kNumDisplayBins;
    using SpectrumFrame = std::array<float, static_cast<size_t>(kSpectrumBins)>;
    void acquireSpectrumSnapshot();
    void releaseSpectrumSnapshot();
    /// 最新の表示用スペクトラム（dB、Analyzer の log-freq kSpectrumBins ビン、スムージング済み）
    const SpectrumFrame& getPreSpectrum() const noexcept { return preSpectrum; }
    const SpectrumFrame& getPostSpectrum() const noexcept { return postSpectrum; }
    /// 新しいフレームを drain するたびに 1 進む（Pre / Post 別）
    juce::uint32 getPreSpectrumGeneration() const noexcept { return preSpectrumGeneration; }
    juce::uint32 getPostSpectrumGeneration() const noexcept { return postSpectrumGeneration; }

    /// ANALYZER_MODE の現在値（0=Off / 1=Pre / 2=Post / 3=Pre+Post）
    int getAnalyzerMode() const noexcept;

    // スマホリモート（JmRemote）。リモート機能なしのビルドでも Editor が同じ API で扱えるようにする。
    struct RemoteInfo
    {
        bool available = false; // このビルドにリモート機能が入っているか（ZEROEQ_ENABLE_REMOTE）
        bool enabled = false;   // 利用者が OFF にしていない（JmRemote Hub が動いていれば自動でつながる）
        bool running = false;   // ハブを見つけて接続処理が動いている
        bool connected = false; // ハブに登録済み
        juce::String status { "Off" };
    };
    RemoteInfo getRemoteInfo() const;
    // Editor の Remote ボタン（メッセージスレッド）
    void setRemoteEnabled(bool enabled);
    // スマホで Identify が押されたら一度だけ true（Editor が枠を点滅させる）
    bool consumeRemoteIdentifyRequest();
#if ZEROEQ_ENABLE_REMOTE
    // スマホの Identify でエディタが閉じていたら、DAW に開くよう頼む（VST3。CLAP は接続部品が直接頼む）
    juce::VST3ClientExtensions* getVST3ClientExtensions() override;
#endif
    // JmRemote Hub が動いているか（ユーザー専用の hub.json を読むだけ）。Remote ボタンを押したときに使う
    bool isRemoteHubRunning() const;

private:
    juce::AudioProcessorValueTreeState parameters;
    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    audioutil::BypassSwitch bypassSwitch; // audio thread のみ（prepare を除く）

    // パラメータから Equalizer::BandSpec を読み出して DSP に反映する。
    void pullBandParamsIntoDSP() noexcept;

    ze::dsp::Equalizer equalizer;

    // 共有スナップショット（acquireMeterSnapshot / acquireSpectrumSnapshot 参照）。
    //  タイマーは 1 本で、どちらかの読み手がいる間だけ動き、読み手のいる方だけ更新する。
    void updateSnapshots();
    void updateMeterSnapshot();
    void updateSpectrumSnapshot();
    void updateSnapshotTimer();
    int meterSnapshotUsers = 0;    // メッセージスレッド専用
    int spectrumSnapshotUsers = 0; // メッセージスレッド専用
    std::atomic<float> snapInPeakL{ 0.0f }, snapInPeakR{ 0.0f }, snapOutPeakL{ 0.0f }, snapOutPeakR{ 0.0f };
    std::atomic<float> snapInRmsL{ 0.0f }, snapInRmsR{ 0.0f }, snapOutRmsL{ 0.0f }, snapOutRmsR{ 0.0f };
    SpectrumFrame preSpectrum{};
    SpectrumFrame postSpectrum{};
    juce::uint32 preSpectrumGeneration = 0;
    juce::uint32 postSpectrumGeneration = 0;
    juce::TimedCallback snapshotTimer{ [this] { updateSnapshots(); } };

#if ZEROEQ_ENABLE_REMOTE
    // 最後に宣言し、デストラクタの最初に破棄する（通信スレッドを止めてから他のメンバーが消えるように）
    std::unique_ptr<jmremote::JuceRemoteSession> remote;
#endif

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ZeroEQAudioProcessor)
};
