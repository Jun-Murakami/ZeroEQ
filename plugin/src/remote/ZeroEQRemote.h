// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#pragma once

// スマホリモート（JmRemote）の製品結線層。ZEROEQ_ENABLE_REMOTE のときだけビルドする。
//  接続・自動 ON・状態保存・トラック名・メーター送信の仕組みは JmRemote の JuceRemoteSession が持ち、
//  ここは「ZeroEQ がスマホに何を見せるか」だけを決める（JmRemote docs/04 の 3 層構造）。

#include <JuceRemoteSession.h>

class ZeroEQAudioProcessor;

namespace ze::remote
{
    // pluginType "zeroeq":
    //  - パラメータ: BYPASS / OUTPUT_GAIN / ANALYZER_MODE / EQ_DB_RANGE と、11 バンドそれぞれの
    //    BAND{i}_ON / BAND{i}_FREQ / BAND{i}_GAIN / BAND{i}_Q / BAND{i}_SLOPE
    //    （BAND{i}_TYPE はバンドごとに固定なので出さない。BOTTOM_PANEL_OPEN はプラグイン画面の状態）
    //  - メーター（Editor と同じ共有スナップショット）:
    //      inPeakL, inPeakR, outPeakL, outPeakR, inRmsL, inRmsR, outRmsL, outRmsR（dBFS、下限 -60）
    //      inMomentary, outMomentary（LKFS）
    //  - スペクトラム（FrameType 2 / Spectrum256。Editor と同じ共有スナップショット）:
    //      Pre 256 バイト + Post 256 バイト（jmremote::spectrumDbToByte: 0..255 = -100..0 dB）。
    //      ANALYZER_MODE で表示しない側は 0。新しいフレームか ANALYZER_MODE の変化があったときだけ送る。
    //  - コマンド: "zeroeq.resetAll"（引数なし。全 11 バンドを既定値に戻す = プラグイン画面の Reset All）。
    //    ui.identify は JuceRemoteSession が処理する。状態（buildStateJson）はない。
    jmremote::JuceRemoteSession::Product makeProduct(ZeroEQAudioProcessor& processor);
}
