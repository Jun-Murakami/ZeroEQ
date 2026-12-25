// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Jun Murakami
#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "ParameterIDs.h"
#include "Version.h"

// CMake 未構成時（IntelliSense/分岐切替直後など、生成済み Version.h が include パスに無い状態）でも
//  コンパイル・解析が通るようフォールバックを定義する。実ビルドでは Version.h の値が優先される。
#ifndef ZEROEQ_VERSION_STRING
 #define ZEROEQ_VERSION_STRING "0.0.0-dev"
#endif
#include "KeyEventForwarder.h"
#include "util/DiagnosticLog.h"

#include <unordered_map>
#include <cmath>

#if defined(JUCE_WINDOWS)
 #include <windows.h>
#endif

#if __has_include(<WebViewFiles.h>)
#include <WebViewFiles.h>
#endif

#ifndef LOCAL_DEV_SERVER_ADDRESS
#define LOCAL_DEV_SERVER_ADDRESS "http://127.0.0.1:5173"
#endif

namespace {

[[maybe_unused]] std::vector<std::byte> streamToVector(juce::InputStream& stream)
{
    const auto sizeInBytes = static_cast<size_t>(stream.getTotalLength());
    std::vector<std::byte> result(sizeInBytes);
    stream.setPosition(0);
    [[maybe_unused]] const auto bytesRead = stream.read(result.data(), result.size());
    jassert(static_cast<size_t>(bytesRead) == sizeInBytes);
    return result;
}

#if !ZEROEQ_DEV_MODE && __has_include(<WebViewFiles.h>)
static const char* getMimeForExtension(const juce::String& extension)
{
    static const std::unordered_map<juce::String, const char*> mimeMap = {
        {{"htm"},   "text/html"},
        {{"html"},  "text/html"},
        {{"txt"},   "text/plain"},
        {{"jpg"},   "image/jpeg"},
        {{"jpeg"},  "image/jpeg"},
        {{"svg"},   "image/svg+xml"},
        {{"ico"},   "image/vnd.microsoft.icon"},
        {{"json"},  "application/json"},
        {{"png"},   "image/png"},
        {{"css"},   "text/css"},
        {{"map"},   "application/json"},
        {{"js"},    "text/javascript"},
        {{"woff2"}, "font/woff2"}};

    if (const auto it = mimeMap.find(extension.toLowerCase()); it != mimeMap.end())
        return it->second;

    jassertfalse;
    return "";
}

#ifndef ZIPPED_FILES_PREFIX
#error "You must provide the prefix of zipped web UI files' paths via ZIPPED_FILES_PREFIX compile definition"
#endif

std::vector<std::byte> getWebViewFileAsBytes(const juce::String& filepath)
{
    juce::MemoryInputStream zipStream{ webview_files::webview_files_zip,
                                       webview_files::webview_files_zipSize,
                                       false };
    juce::ZipFile zipFile{ zipStream };

    const auto fullPath = ZIPPED_FILES_PREFIX + filepath;
    if (auto* zipEntry = zipFile.getEntry(fullPath))
    {
        const std::unique_ptr<juce::InputStream> entryStream{ zipFile.createStreamForEntry(*zipEntry) };
        if (entryStream == nullptr) { jassertfalse; return {}; }
        return streamToVector(*entryStream);
    }
    return {};
}
#else
[[maybe_unused]] static std::vector<std::byte> getWebViewFileAsBytes(const juce::String& filepath)
{
    juce::ignoreUnused(filepath);
    return {};
}
#endif

#if defined(JUCE_WINDOWS)
static void queryWindowDpi(HWND hwnd, int& outDpi, double& outScale)
{
    outDpi = 0;
    outScale = 1.0;
    if (hwnd == nullptr) return;

    HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr)
    {
        using GetDpiForWindowFn = UINT (WINAPI*)(HWND);
        auto pGetDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(::GetProcAddress(user32, "GetDpiForWindow"));
        if (pGetDpiForWindow != nullptr)
        {
            const UINT dpi = pGetDpiForWindow(hwnd);
            if (dpi != 0)
            {
                outDpi = static_cast<int>(dpi);
                outScale = static_cast<double>(dpi) / 96.0;
                return;
            }
        }
    }

    HMODULE shcore = ::LoadLibraryW(L"Shcore.dll");
    if (shcore != nullptr)
    {
        using GetDpiForMonitorFn = HRESULT (WINAPI*)(HMONITOR, int, UINT*, UINT*);
        auto pGetDpiForMonitor = reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(shcore, "GetDpiForMonitor"));
        if (pGetDpiForMonitor != nullptr)
        {
            HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            UINT dpiX = 0, dpiY = 0;
            if (SUCCEEDED(pGetDpiForMonitor(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dpiX, &dpiY)))
            {
                outDpi = static_cast<int>(dpiX);
                outScale = static_cast<double>(dpiX) / 96.0;
            }
        }
        ::FreeLibrary(shcore);
    }
}
#endif

} // namespace

// WebView2/Chromium の起動前にコマンドライン引数（--force-device-scale-factor=1）を
// 注入。ProTools Windows (AAX) 等 DPI 非対応ホスト対策。
static juce::WebBrowserComponent::Options makeWebViewOptionsWithPreLaunchArgs(const juce::AudioProcessor& /*processor*/)
{
   #if defined(JUCE_WINDOWS)
    if (juce::PluginHostType().isProTools()
        && juce::PluginHostType::getPluginLoadedAs() == juce::AudioProcessor::WrapperType::wrapperType_AAX)
    {
        const char* kEnvName = "WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS";
        const char* kArg     = "--force-device-scale-factor=1";

        char*  existing = nullptr;
        size_t len = 0;
        if (_dupenv_s(&existing, &len, kEnvName) == 0 && existing != nullptr)
        {
            std::string combined(existing);
            free(existing);
            if (combined.find("--force-device-scale-factor") == std::string::npos)
            {
                if (! combined.empty()) combined += ' ';
                combined += kArg;
                _putenv_s(kEnvName, combined.c_str());
            }
        }
        else
        {
            _putenv_s(kEnvName, kArg);
        }
    }
   #endif
    return juce::WebBrowserComponent::Options{};
}

//==============================================================================
//  バンド relay / attachment を populate するヘルパ
//==============================================================================
namespace {

template <typename RelayT>
static std::vector<std::unique_ptr<RelayT>> makeBandRelays(juce::String (*idFn)(int))
{
    std::vector<std::unique_ptr<RelayT>> out;
    out.reserve(ze::id::kNumBands);
    for (int i = 0; i < ze::id::kNumBands; ++i)
        out.push_back(std::make_unique<RelayT>(idFn(i)));
    return out;
}

template <typename AttachT, typename RelayT>
static std::vector<std::unique_ptr<AttachT>>
makeBandAttachments(juce::AudioProcessorValueTreeState& apvts,
                    const std::vector<std::unique_ptr<RelayT>>& relays,
                    juce::String (*idFn)(int))
{
    std::vector<std::unique_ptr<AttachT>> out;
    out.reserve(ze::id::kNumBands);
    for (int i = 0; i < ze::id::kNumBands; ++i)
    {
        auto* param = apvts.getParameter(idFn(i));
        jassert(param != nullptr);
        out.push_back(std::make_unique<AttachT>(*param, *relays[static_cast<size_t>(i)], nullptr));
    }
    return out;
}

} // namespace

//==============================================================================

ZeroEQAudioProcessorEditor::ZeroEQAudioProcessorEditor(ZeroEQAudioProcessor& p)
    : AudioProcessorEditor(&p),
      audioProcessor(p),
      webBypassRelay           { ze::id::BYPASS.getParamID() },
      webOutputGainRelay       { ze::id::OUTPUT_GAIN.getParamID() },
      webAnalyzerModeRelay     { ze::id::ANALYZER_MODE.getParamID() },
      webBottomPanelOpenRelay  { ze::id::BOTTOM_PANEL_OPEN.getParamID() },
      webEqDbRangeRelay        { ze::id::EQ_DB_RANGE.getParamID() },
      bypassAttachment         { *p.getState().getParameter(ze::id::BYPASS.getParamID()),            webBypassRelay,          nullptr },
      outputGainAttachment     { *p.getState().getParameter(ze::id::OUTPUT_GAIN.getParamID()),       webOutputGainRelay,      nullptr },
      analyzerModeAttachment   { *p.getState().getParameter(ze::id::ANALYZER_MODE.getParamID()),     webAnalyzerModeRelay,    nullptr },
      bottomPanelOpenAttachment{ *p.getState().getParameter(ze::id::BOTTOM_PANEL_OPEN.getParamID()), webBottomPanelOpenRelay, nullptr },
      eqDbRangeAttachment      { *p.getState().getParameter(ze::id::EQ_DB_RANGE.getParamID()),       webEqDbRangeRelay,       nullptr },
      bandOnRelays          { makeBandRelays<juce::WebToggleButtonRelay>(&ze::id::bandOnID)    },
      bandTypeRelays        { makeBandRelays<juce::WebComboBoxRelay>    (&ze::id::bandTypeID)  },
      bandFreqRelays        { makeBandRelays<juce::WebSliderRelay>      (&ze::id::bandFreqID)  },
      bandGainRelays        { makeBandRelays<juce::WebSliderRelay>      (&ze::id::bandGainID)  },
      bandQRelays           { makeBandRelays<juce::WebSliderRelay>      (&ze::id::bandQID)     },
      bandSlopeRelays       { makeBandRelays<juce::WebComboBoxRelay>    (&ze::id::bandSlopeID) },
      bandOnAttachments     { makeBandAttachments<juce::WebToggleButtonParameterAttachment>(p.getState(), bandOnRelays,    &ze::id::bandOnID)    },
      bandTypeAttachments   { makeBandAttachments<juce::WebComboBoxParameterAttachment>    (p.getState(), bandTypeRelays,  &ze::id::bandTypeID)  },
      bandFreqAttachments   { makeBandAttachments<juce::WebSliderParameterAttachment>      (p.getState(), bandFreqRelays,  &ze::id::bandFreqID)  },
      bandGainAttachments   { makeBandAttachments<juce::WebSliderParameterAttachment>      (p.getState(), bandGainRelays,  &ze::id::bandGainID)  },
      bandQAttachments      { makeBandAttachments<juce::WebSliderParameterAttachment>      (p.getState(), bandQRelays,     &ze::id::bandQID)     },
      bandSlopeAttachments  { makeBandAttachments<juce::WebComboBoxParameterAttachment>    (p.getState(), bandSlopeRelays, &ze::id::bandSlopeID) },
      webView{
          [this]() {
              auto opts = makeWebViewOptionsWithPreLaunchArgs(audioProcessor)
                  .withBackend(juce::WebBrowserComponent::Options::Backend::webview2)
                  .withWinWebView2Options(
                      juce::WebBrowserComponent::Options::WinWebView2{}
                          .withBackgroundColour(juce::Colour(0xFF202428))
                          .withUserDataFolder(juce::File::getSpecialLocation(
                              juce::File::SpecialLocationType::tempDirectory)))
                  .withWebViewLifetimeListener(&webViewLifetimeGuard)
                  .withNativeIntegrationEnabled()
                  .withInitialisationData("vendor", "ZeroEQ")
                  .withInitialisationData("pluginName", "ZeroEQ")
                  .withInitialisationData("pluginVersion", ZEROEQ_VERSION_STRING)
                  .withOptionsFrom(controlParameterIndexReceiver)
                  .withOptionsFrom(webBypassRelay)
                  .withOptionsFrom(webOutputGainRelay)
                  .withOptionsFrom(webAnalyzerModeRelay)
                  .withOptionsFrom(webBottomPanelOpenRelay)
                  .withOptionsFrom(webEqDbRangeRelay);

              for (auto& r : bandOnRelays)    opts = opts.withOptionsFrom(*r);
              for (auto& r : bandTypeRelays)  opts = opts.withOptionsFrom(*r);
              for (auto& r : bandFreqRelays)  opts = opts.withOptionsFrom(*r);
              for (auto& r : bandGainRelays)  opts = opts.withOptionsFrom(*r);
              for (auto& r : bandQRelays)     opts = opts.withOptionsFrom(*r);
              for (auto& r : bandSlopeRelays) opts = opts.withOptionsFrom(*r);

              opts = opts
                  .withNativeFunction(
                      juce::Identifier{"system_action"},
                      [this](const juce::Array<juce::var>& args,
                             juce::WebBrowserComponent::NativeFunctionCompletion completion)
                      { handleSystemAction(args, std::move(completion)); })
                  .withNativeFunction(
                      juce::Identifier{"window_action"},
                      [this](const juce::Array<juce::var>& args,
                             juce::WebBrowserComponent::NativeFunctionCompletion completion)
                      {
                          auto clampW = [](int w) { return juce::jlimit(kMinWidth,  kMaxWidth,  w); };
                          auto clampH = [](int h) { return juce::jlimit(kMinHeight, kMaxHeight, h); };
                          if (args.size() > 0)
                          {
                              const auto action = args[0].toString();
                              // ドラッグ開始時に CSS px → 論理 px の換算比率を 1 回だけ確定（MixCompare 方式）。
                              if (action == "resizeBegin" && args.size() >= 3)
                              {
                                  const double cssW = static_cast<double>(args[1]);
                                  const double cssH = static_cast<double>(args[2]);
                                  webResizeRatioW = (cssW > 0.0) ? static_cast<double>(getWidth())  / cssW : 1.0;
                                  webResizeRatioH = (cssH > 0.0) ? static_cast<double>(getHeight()) / cssH : 1.0;
                                  completion(juce::var{ true });
                                  return;
                              }
                              // WebUI 読込時。args = (innerWidth, innerHeight, devicePixelRatio)。
                              if (action == "apply_layout" && args.size() >= 3)
                              {
                                  const double cssW = static_cast<double>(args[1]);
                                  const double cssH = static_cast<double>(args[2]);
                                  // Win/mac は従来どおり ratio = 論理px/CSS px（通常 1）を維持してリサイズ換算に使う。
                                  webResizeRatioW = (cssW > 0.0) ? static_cast<double>(getWidth())  / cssW : 1.0;
                                  webResizeRatioH = (cssH > 0.0) ? static_cast<double>(getHeight()) / cssH : 1.0;
                                  // 真のディスプレイ倍率 webViewDpr(= args[3] の devicePixelRatio)を確定し、
                                  //  applyDisplayScale で Linux 埋め込み時のウィンドウ物理サイズを補正する。
                                  lastWebViewDpr = (args.size() >= 4) ? static_cast<double>(args[3]) : -1.0;
                                  applyDisplayScale();
                                  completion(juce::var{ true });
                                  return;
                              }
                              if (action == "resizeTo" && args.size() >= 3)
                              {
                                  lastHandleResizeMs = juce::Time::getMillisecondCounter();
                                  // args は CSS px。CSS(設計)空間でクランプ → ratio を掛けて論理 px へ（Linux は ratio==1）。
                                  const int cssW = clampW(juce::roundToInt((double) args[1]));
                                  const int cssH = clampH(juce::roundToInt((double) args[2]));
                                  applyWindowResize(juce::roundToInt(cssW * webResizeRatioW),
                                                    juce::roundToInt(cssH * webResizeRatioH),
                                                    std::move(completion));
                                  return;
                              }
                              if (action == "resizeBy" && args.size() >= 3)
                              {
                                  lastHandleResizeMs = juce::Time::getMillisecondCounter();
                                  const int dw = juce::roundToInt((double) args[1]);
                                  const int dh = juce::roundToInt((double) args[2]);
                                  setSize(clampW(getWidth() + dw), clampH(getHeight() + dh));
                                  completion(juce::var{ true });
                                  return;
                              }
                          }
                          completion(juce::var{ false });
                      })
                  // スマホリモート（JmRemote）
                  // - 引数: "status"（既定） / "toggle" / "set", <bool> / "check_hub"（hubRunning も返す。Remote ボタンを押したとき）
                  // - 戻り値: { available, enabled, running, connected, status }。変化は "remoteStatus" イベントでも届く
                  .withNativeFunction(
                      juce::Identifier{"remote_action"},
                      [this](const juce::Array<juce::var>& args,
                             juce::WebBrowserComponent::NativeFunctionCompletion completion)
                      {
                          remoteUiReady = true;
                          const juce::String action = (args.size() >= 1) ? args[0].toString() : juce::String{"status"};
                          if (action == "toggle")
                              audioProcessor.setRemoteEnabled(!audioProcessor.getRemoteInfo().enabled);
                          else if (action == "set" && args.size() >= 2)
                              audioProcessor.setRemoteEnabled(static_cast<bool>(args[1]));
                          auto result = remoteInfoToVar(audioProcessor.getRemoteInfo());
                          if (action == "check_hub")
                              result.getDynamicObject()->setProperty("hubRunning", audioProcessor.isRemoteHubRunning());
                          completion(result);
                      })
                  .withNativeFunction(
                      juce::Identifier{"open_url"},
                      [](const juce::Array<juce::var>& args,
                         juce::WebBrowserComponent::NativeFunctionCompletion completion)
                      {
                          if (args.size() > 0)
                              juce::URL(args[0].toString()).launchInDefaultBrowser();
                          completion(juce::var{ true });
                      })
                  .withResourceProvider([this](const juce::String& url) { return getResource(url); });
              return opts;
          }()
      }
{
   #if ZEROEQ_DEV_MODE
    useLocalDevServer = true;
   #else
    useLocalDevServer = false;
   #endif

    addAndMakeVisible(webView);

    // 編集サイズの永続化。ホストのウィンドウサイズ記憶はフォーマット/ホスト依存で不安定
    //  （VST3 on Bitwig、Cubase Mac、Pro Tools、Logic、Linux 等で復元されない/丸められる）。
    //  そこで TinyVU と同様に APVTS state へ editorWidth/editorHeight を自前保存し、
    //  ここで強制復元してホスト・フォーマット非依存にする。保存単位は Linux=CSS px / Win・mac=論理 px。
    const auto apvtsState = audioProcessor.getState().state;
    restoredFromSavedSize = apvtsState.hasProperty("editorWidth") && apvtsState.hasProperty("editorHeight");
    const int savedW = static_cast<int>(apvtsState.getProperty("editorWidth",  760));
    const int savedH = static_cast<int>(apvtsState.getProperty("editorHeight", 540));
    const int restoreW = juce::jlimit(kMinWidth,  kMaxWidth,  savedW);
    const int restoreH = juce::jlimit(kMinHeight, kMaxHeight, savedH);

    // 設計サイズ（CSS px == Linux 固定後の論理px）。保存値 editorWidth/Height も CSS px で一貫。
    designTargetW = 760;
    designTargetH = 540;
    setSize(restoreW, restoreH);

    resizerConstraints.setSizeLimits(kMinWidth, kMinHeight, kMaxWidth, kMaxHeight);
#if JUCE_LINUX || JUCE_BSD
    // Linux: Bitwig 等はホスト枠ドラッグをプラグインへ転送せず、枠を広げても黒余白が増えるだけ
    //  なので「ユーザーによる枠リサイズは不可」とホストへ申告する（canResize/guiCanResize=false）。
    //  リサイズは自前 WebUI ハンドル経由のみ。setResizeLimits は min≠max で resizableByHost を
    //  true に戻すため使わず、独自 constrainer を設定して制限を管理する。
    setConstrainer(&resizerConstraints);
    setResizable(false, false);
#else
    setResizable(true, true);
    setResizeLimits(kMinWidth, kMinHeight, kMaxWidth, kMaxHeight);
#endif

    resizer.reset(new juce::ResizableCornerComponent(this, &resizerConstraints));
    addAndMakeVisible(resizer.get());
    resizer->setAlwaysOnTop(true);

    if (auto* hostConstrainer = getConstrainer())
        hostConstrainer->setMinimumOnscreenAmounts(50, 50, 50, 50);

    if (useLocalDevServer)
        webView.goToURL(LOCAL_DEV_SERVER_ADDRESS);
    else
    {
        startupMonitor = std::make_unique<wvdiag::WebViewStartupMonitor>(
            *this, webView, ZEROEQ_PRODUCT_NAME, ZEROEQ_VERSION_STRING,
            wvdiag::DiagnosticLog::getLogDirectory(), &wvdiag::DiagnosticLog::log);
        webView.goToURL(juce::WebBrowserComponent::getResourceProviderRoot());
    }

    // 一部ホスト（Pro Tools AAX, Cubase など）はコンストラクタ中の setSize を無視したり、
    //  独自保存サイズで最初の resized() を呼ぶため、次のメッセージループで復元サイズへ強制復帰させる。
    juce::Component::SafePointer<ZeroEQAudioProcessorEditor> safeSelf { this };
    juce::MessageManager::callAsync([safeSelf, restoreW, restoreH]()
    {
        if (safeSelf == nullptr) return;
        if (safeSelf->getWidth() != restoreW || safeSelf->getHeight() != restoreH)
            safeSelf->setSize(restoreW, restoreH);
    });

    // メーターとスペクトラムは Processor の共有スナップショットから読む
    //  （スマホリモートと減衰を二重に進めたり、アナライザのフレームを取り合ったりしない）。
    //  開く前に drain されたフレームは送らず、次の新しいフレームから送る（以前と同じ）。
    audioProcessor.acquireMeterSnapshot();
    audioProcessor.acquireSpectrumSnapshot();
    lastPreSpectrumGeneration  = audioProcessor.getPreSpectrumGeneration();
    lastPostSpectrumGeneration = audioProcessor.getPostSpectrumGeneration();

    // 60Hz。メーター / スペクトラム / DPI ポーリングの駆動源。
    // ディスプレイ vsync と合い、スペクトラム描画が 30Hz より滑らかに見える。
    startTimerHz(60);
}

ZeroEQAudioProcessorEditor::~ZeroEQAudioProcessorEditor()
{
    isShuttingDown.store(true, std::memory_order_release);
    stopTimer();
    audioProcessor.releaseSpectrumSnapshot();
    audioProcessor.releaseMeterSnapshot();

#if JUCE_LINUX || JUCE_BSD
    // 保留中のリサイズ ack completion は呼ばずに破棄（破棄中の WebView へのコールバックを避ける）。
    resizeAckPending = false;
    pendingResizeCompletion = {};
#endif

    // WebView を明示的に teardown してから破棄する。これをしないと Linux + NVIDIA で
    //  Standalone 終了時に WebKit/EGL のクリーンアップ順序が崩れ、libEGL_nvidia の atexit で
    //  SEGV する（JUCE 8.0.13 の外部サブプロセス化とあわせて確実にする。MixCompare と同じ手順）。
    if (webViewLifetimeGuard.isConstructed())
    {
        webView.goToURL("about:blank");
        webView.stop();
        webView.setVisible(false);
    }
    removeChildComponent(&webView);
}

void ZeroEQAudioProcessorEditor::paint(juce::Graphics& g)
{
    g.fillAll(juce::Colour(0xFF202428));
}

void ZeroEQAudioProcessorEditor::resized()
{
    webView.setBounds(getLocalBounds());
    if (resizer)
    {
        const int gripperSize = 24;
        resizer->setBounds(getWidth() - gripperSize, getHeight() - gripperSize, gripperSize, gripperSize);
        resizer->toFront(true);
    }

    // 編集サイズを APVTS state（in-memory ValueTree）へ控える。実際のディスク永続化は host の
    //  getStateInformation（= プロジェクト保存／クローズ時）でのみ起きるので、ここでの setProperty は
    //  「保存」ではなく現在値の追従にすぎない（保存しっぱなしにはならない）。
    //  Linux は peerScale を DPR に固定済みのため getWidth() == CSS px。Win/mac は従来どおり論理px。
    auto state = audioProcessor.getState().state;
    state.setProperty("editorWidth",  getWidth(),  nullptr);
    state.setProperty("editorHeight", getHeight(), nullptr);

#if JUCE_LINUX || JUCE_BSD
    // ホスト主導の resized()（= guiSetSize/onSize の echo）が着地したら保留 resizeTo を確定。
    //  自分の setSize 起因（resizeSelfDriven）はホスト確定ではないので無視する。
    if (resizeAckPending && !resizeSelfDriven)
        resolveResizeAck();
#endif
}

void ZeroEQAudioProcessorEditor::resolveResizeAck()
{
    if (!resizeAckPending)
        return;
    resizeAckPending = false;
    auto completion = std::move(pendingResizeCompletion);
    pendingResizeCompletion = {};
    if (completion)
        completion(juce::var{ true });
}

void ZeroEQAudioProcessorEditor::applyDisplayScale()
{
#if JUCE_LINUX || JUCE_BSD
    // ※ この transform 補正は Linux 専用。macOS(WKWebView)/Windows(WebView2) は Retina・高DPI を native に
    //   処理するため transform 不要。macOS では getPlatformScaleFactor() が Retina でも 1.0 を返す一方
    //   devicePixelRatio は 2.0 のため、無条件適用すると s=2.0 で窓が倍に膨らむ。Windows は両者一致で偶然
    //   s=1.0 に収束するだけ。将来の DPI 不一致事故も含め Linux/BSD 以外では一切走らせない。
    // 補正の目的は「WebView の CSS ビューポートを設計値へ一致させる」こと。WebView 物理px = 設計CSS × T ×
    //  peerScale、CSS ビューポート = 物理px / webViewDpr。一致解は wrapperType に依らず T = webViewDpr / peerScale。
    //  peerScale = getPlatformScaleFactor() は「OS/JUCE が既にウィンドウを何倍に物理拡大したか」の権威値
    //  （Linux は display->scale / globalScale）なので、この 1 式で「OS 拡大済み(peerScale==webViewDpr)→T=1.0」
    //  「OS 未拡大(peerScale=1.0,webViewDpr=2.0)→T=2.0」の双方が成立し二重拡大も自動回避される。
    //  かつて Standalone を setTransform({}) で除外していたが、KDE/Wayland(XWayland) では JUCE の display->scale が
    //  gsettings(scaling-factor=1) を拾って 1.0 になる一方 WebKitGTK は GDK スケール 2 で webViewDpr=2.0 のため、
    //  transform 無しだと窓が小さく CSS ビューポートが潰れてレイアウトが崩れる。よって Standalone も同式を適用する
    //  （StandaloneFilterWindow の getSizeToContainEditor が editor->getTransform() を見て窓サイズを追従させる）。
    double peerScale = 1.0;
    if (auto* p = getPeer())
    {
        const double ps = p->getPlatformScaleFactor();
        if (ps > 0.0)
            peerScale = ps;
    }
    const float s = (lastWebViewDpr > 0.0) ? (float) (lastWebViewDpr / peerScale) : 1.0f;
    setTransform(juce::AffineTransform::scale(s));

    settleReconcileDone = false;
    lastResizeActivityMs = juce::Time::getMillisecondCounter();
#endif
}

void ZeroEQAudioProcessorEditor::setScaleFactor(float /*newHostScale*/)
{
    applyDisplayScale();
}

void ZeroEQAudioProcessorEditor::applyWindowResize(
    int targetW, int targetH, juce::WebBrowserComponent::NativeFunctionCompletion completion)
{
#if JUCE_LINUX || JUCE_BSD
    // Linux 限定の「真のバックプレッシャ」: completion を即返さず、ホストが実際にリサイズし終える
    //  （resized() が再発火する）まで保留する。JS は往復1件ずつ送るようになり、高頻度送信で
    //  ホストがリクエストを取りこぼす齟齬（黒残り/見切れ）を防ぐ。
    resolveResizeAck();  // 以前の保留が残っていれば先に解決（安全策）
    // 再同期ジグルの 1px 戻しが残っていれば取り消す。残すと次の tick が、この要求を古いサイズで上書きする。
    resyncStep2Pending = false;
    lastResizeActivityMs = juce::Time::getMillisecondCounter();
    settleReconcileDone = false;

    if (getWidth() != targetW || getHeight() != targetH)
    {
        pendingResizeCompletion = std::move(completion);
        resizeAckPending = true;
        resizeAckStartMs = juce::Time::getMillisecondCounter();
        const juce::ScopedValueSetter<bool> selfDriven(resizeSelfDriven, true);
        setSize(targetW, targetH);
        // ホストが echo を返さない場合は timerCallback の安全タイムアウトで確定。
    }
    else
    {
        completion(juce::var{ true });  // サイズ不変なら往復不要
    }
#else
    // Windows / macOS: 従来どおり即時 setSize + 即完了。
    setSize(targetW, targetH);
    completion(juce::var{ true });
#endif
}

void ZeroEQAudioProcessorEditor::updatePeerBoundsActivity(juce::uint32 nowMs)
{
    if (auto* peer = getPeer())
    {
        const auto bounds = peer->getBounds();
        if (haveLastPeerBounds && bounds != lastPeerBounds)
            lastPeerBoundsChangeMs = nowMs;

        lastPeerBounds = bounds;
        haveLastPeerBounds = true;
    }
}

bool ZeroEQAudioProcessorEditor::shouldPauseRealtimeEvents(juce::uint32 nowMs) const
{
    return (nowMs - lastHandleResizeMs < kResizeQuietMs)
        || (nowMs - lastPeerBoundsChangeMs < kPeerBoundsQuietMs);
}

std::optional<ZeroEQAudioProcessorEditor::Resource>
ZeroEQAudioProcessorEditor::getResource(const juce::String& url) const
{
   #if ZEROEQ_DEV_MODE
    juce::ignoreUnused(url);
    return std::nullopt;
   #else
    if (startupMonitor != nullptr)
        startupMonitor->pageRequested(url);

    #if __has_include(<WebViewFiles.h>)
    const auto cleaned = url.startsWith("/") ? url.substring(1) : url;
    const auto resourcePath = cleaned.isEmpty() ? juce::String("index.html") : cleaned;
    const auto bytes = getWebViewFileAsBytes(resourcePath);
    if (bytes.empty())
        return std::nullopt;

    const auto extension = resourcePath.fromLastOccurrenceOf(".", false, false);
    return Resource{ std::move(bytes), juce::String(getMimeForExtension(extension)) };
    #else
    juce::ignoreUnused(url);
    return std::nullopt;
    #endif
   #endif
}

void ZeroEQAudioProcessorEditor::handleSystemAction(const juce::Array<juce::var>& args,
                                                     juce::WebBrowserComponent::NativeFunctionCompletion completion)
{
    if (args.size() > 0)
    {
        const auto action = args[0].toString();
        if (action == "ready")
        {
            if (startupMonitor != nullptr)
                startupMonitor->frontendReady();

            juce::DynamicObject::Ptr init{ new juce::DynamicObject{} };
            init->setProperty("pluginName", "ZeroEQ");
            init->setProperty("version", ZEROEQ_VERSION_STRING);
            init->setProperty("numBands", ze::id::kNumBands);
            completion(juce::var{ init.get() });
            return;
        }
        if (action == "forward_key_event" && args.size() >= 2)
        {
            const bool forwarded = ze::KeyEventForwarder::forwardKeyEventToHost(args[1], this);
            completion(juce::var{ forwarded });
            return;
        }
    }
    completion(juce::var{});
}

#if defined(JUCE_WINDOWS)
void ZeroEQAudioProcessorEditor::pollAndMaybeNotifyDpiChange()
{
    auto* peer = getPeer();
    if (peer == nullptr) return;

    HWND hwnd = (HWND) peer->getNativeHandle();
    int dpi = 0;
    double scale = 1.0;
    queryWindowDpi(hwnd, dpi, scale);
    if (dpi <= 0) return;

    const bool scaleChanged = std::abs(lastHwndScaleFactor - scale) >= 0.01;
    const bool dpiChanged   = lastHwndDpi != dpi;
    if (! (scaleChanged || dpiChanged)) return;

    lastHwndScaleFactor = scale;
    lastHwndDpi = dpi;

    juce::DynamicObject::Ptr payload{ new juce::DynamicObject{} };
    payload->setProperty("scale", scale);
    payload->setProperty("dpi", dpi);
    webView.emitEventIfBrowserIsVisible("dpiScaleChanged", payload.get());

    const int w = getWidth();
    const int h = getHeight();
    setSize(w + 1, h + 1);
    setSize(w, h);
}
#endif

void ZeroEQAudioProcessorEditor::timerCallback()
{
    const auto nowMs = juce::Time::getMillisecondCounter();

#if JUCE_LINUX || JUCE_BSD
    // リサイズ ack の安全タイムアウト: ホストが echo を返さない場合でも保留 completion を必ず
    //  解決し、JS のバックプレッシャがフリーズしないようにする（~45ms = 最低 ~22fps を保証）。
    //  ※ 下の resize-quiet 早期 return より前に置く。resize 中も ack を解決する必要があるため。
    if (resizeAckPending
        && (nowMs - resizeAckStartMs) > 45)
        resolveResizeAck();
#endif

    if (isShuttingDown.load(std::memory_order_acquire)) return;
    if (! webViewLifetimeGuard.isConstructed()) return;

    updatePeerBoundsActivity(nowMs);

    // ハンドルリサイズ中または host window の移動/サイズ変化直後は、meter/spectrum の
    // ネイティブ→JS 送出を一時停止する。これらは毎フレーム JSON シリアライズ +
    // evaluateJavascript でメッセージスレッドと WebView の JS スレッド双方を占有するため、
    // 送り続けると WebView 側にイベントが溜まり、操作や描画が固まって見える。
    if (shouldPauseRealtimeEvents(nowMs))
        return;

#if JUCE_LINUX || JUCE_BSD
    // リサイズ落ち着き後の強制再同期（2 tick に分割した 1px ジグル）。editor が既に最終サイズだと
    //  resized() が発火せず、ホストのコンテナ窓が中間サイズで取り残されても再同期されない。
    //  1px だけ変えて戻すことで guiRequestResize/webView.setBounds を再発火させ収束。2 tick に
    //  分けるのは、同期連続 setBounds が WebKitGTK の描画を固める不具合を避けるため。
    if (resyncStep2Pending)
    {
        resyncStep2Pending = false;
        const juce::ScopedValueSetter<bool> selfDriven(resizeSelfDriven, true);
        setSize(resyncTargetW, resyncTargetH);
    }
    else if (!settleReconcileDone
        && !resizeAckPending
        && isVisible()
        && (nowMs - lastResizeActivityMs) > 120)
    {
        settleReconcileDone = true;
        resyncTargetW = getWidth();
        resyncTargetH = getHeight();
        resyncStep2Pending = true;
        const juce::ScopedValueSetter<bool> selfDriven(resizeSelfDriven, true);
        setSize(resyncTargetW, juce::jmax(1, resyncTargetH - 1));
    }
#endif

   #if defined(JUCE_WINDOWS)
    pollAndMaybeNotifyDpiChange();
   #endif

    updateRemoteUi();

    // ---- メーター ----
    //  値は Processor の共有スナップショット（60Hz で区間最大を読んで約 20 dB/sec で減衰させた値。
    //  読み手が Editor とスマホリモートの 2 つになっても減衰の速さは変わらない）。
    //  Momentary は内部で 400ms スライディング窓の積算を持つため decay 不要。
    const auto snapshot = audioProcessor.getMeterSnapshot();

    const float inPeakL  = snapshot.inPeakL;
    const float inPeakR  = snapshot.inPeakR;
    const float outPeakL = snapshot.outPeakL;
    const float outPeakR = snapshot.outPeakR;

    const float inRmsL  = snapshot.inRmsL;
    const float inRmsR  = snapshot.inRmsR;
    const float outRmsL = snapshot.outRmsL;
    const float outRmsR = snapshot.outRmsR;

    if (nowMs - lastMeterEmitMs >= kMeterEmitIntervalMs)
    {
        lastMeterEmitMs = nowMs;

        juce::DynamicObject::Ptr meter { new juce::DynamicObject{} };
        juce::DynamicObject::Ptr input { new juce::DynamicObject{} };
        juce::DynamicObject::Ptr output{ new juce::DynamicObject{} };

        input ->setProperty("peakLeft",  juce::Decibels::gainToDecibels(inPeakL,  -60.0f));
        input ->setProperty("peakRight", juce::Decibels::gainToDecibels(inPeakR,  -60.0f));
        input ->setProperty("rmsLeft",   juce::Decibels::gainToDecibels(inRmsL,   -60.0f));
        input ->setProperty("rmsRight",  juce::Decibels::gainToDecibels(inRmsR,   -60.0f));
        input ->setProperty("momentary", static_cast<double>(audioProcessor.inputMomentary.getMomentaryLKFS()));

        output->setProperty("peakLeft",  juce::Decibels::gainToDecibels(outPeakL, -60.0f));
        output->setProperty("peakRight", juce::Decibels::gainToDecibels(outPeakR, -60.0f));
        output->setProperty("rmsLeft",   juce::Decibels::gainToDecibels(outRmsL,  -60.0f));
        output->setProperty("rmsRight",  juce::Decibels::gainToDecibels(outRmsR,  -60.0f));
        output->setProperty("momentary", static_cast<double>(audioProcessor.outputMomentary.getMomentaryLKFS()));

        meter->setProperty("input",  input.get());
        meter->setProperty("output", output.get());

        webView.emitEventIfBrowserIsVisible("meterUpdate", meter.get());
    }

    // ---- Spectrum（Pre / Post）----
    //  Processor の共有スナップショット（60Hz で drainAndCompute した結果）に新フレームが来た側だけ emit する。
    //  Pre / Post はそれぞれ ANALYZER_MODE に応じて processBlock が積んだ側だけ世代が進む（以前の
    //  drainAndCompute の戻り値と同じ選び方）。UI 側は受信した配列を log-freq ビン（kNumDisplayBins 個）
    //  として描画すれば良い。
    if (nowMs - lastSpectrumEmitMs < kSpectrumEmitIntervalMs)
        return;

    if (audioProcessor.getAnalyzerMode() == 0)
        return;

    lastSpectrumEmitMs = nowMs;

    const auto preGeneration  = audioProcessor.getPreSpectrumGeneration();
    const auto postGeneration = audioProcessor.getPostSpectrumGeneration();
    const bool havePre  = preGeneration  != lastPreSpectrumGeneration;
    const bool havePost = postGeneration != lastPostSpectrumGeneration;
    lastPreSpectrumGeneration  = preGeneration;
    lastPostSpectrumGeneration = postGeneration;

    if (havePre || havePost)
    {
        juce::DynamicObject::Ptr spec{ new juce::DynamicObject{} };
        spec->setProperty("numBins", ze::dsp::Analyzer::kNumDisplayBins);

        auto toArray = [](const ZeroEQAudioProcessor::SpectrumFrame& src)
        {
            juce::Array<juce::var> out;
            out.ensureStorageAllocated(static_cast<int>(src.size()));
            for (const float v : src)
                out.add(juce::var{ static_cast<double>(v) });
            return out;
        };

        if (havePre)  spec->setProperty("pre",  toArray(audioProcessor.getPreSpectrum()));
        if (havePost) spec->setProperty("post", toArray(audioProcessor.getPostSpectrum()));

        webView.emitEventIfBrowserIsVisible("spectrumUpdate", spec.get());
    }
}

juce::var ZeroEQAudioProcessorEditor::remoteInfoToVar(const ZeroEQAudioProcessor::RemoteInfo& info)
{
    juce::DynamicObject::Ptr obj { new juce::DynamicObject{} };
    obj->setProperty("available", info.available);
    obj->setProperty("enabled", info.enabled);
    obj->setProperty("running", info.running);
    obj->setProperty("connected", info.connected);
    obj->setProperty("status", info.status);
    return juce::var(obj.get());
}

void ZeroEQAudioProcessorEditor::updateRemoteUi()
{
    // スマホの "Identify": プラグイン枠を点滅させて、どのインスタンスか見分けられるようにする
    if (remoteUiReady && audioProcessor.consumeRemoteIdentifyRequest())
        webView.emitEventIfBrowserIsVisible("remoteIdentify", juce::var{ true });

    // 接続状態は変化したときだけ WebUI へ送る（timerCallback は 60Hz なので約 4Hz で確認）
    if (++remoteStatusTick < 15)
        return;
    remoteStatusTick = 0;
    const auto info = audioProcessor.getRemoteInfo();
    if (info.available && (info.enabled != lastRemoteInfo.enabled || info.running != lastRemoteInfo.running
                           || info.connected != lastRemoteInfo.connected || info.status != lastRemoteInfo.status))
    {
        lastRemoteInfo = info;
        webView.emitEventIfBrowserIsVisible("remoteStatus", remoteInfoToVar(info));
    }
}
