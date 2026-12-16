#include <juce_core/juce_core.h>

#include "core/ConnectionMonitor.h"
#include "core/Params.h"
#include "core/StatsLog.h"

#include <cmath>
#include <limits>
#include <optional>

// ===== SECTION: AppLogicTests =====
// カテゴリAppLogic（quick）。docs/plan.md 3章T-006「テスト AppLogic（設定）」・
// T-007「テスト ConnectionMonitor・StatsLog」参照。
// sanitize()・presetFromId()・ConnectionMonitor・StatsLogはvc_core（GUI・デバイス非依存）にあるため、
// ここで直接検証できる。

namespace
{

// -Wfloat-equal: 丸めた値や定数どうしの完全一致を確かめる比較（意図した完全一致）。
bool same (float a, float b) noexcept
{
    return juce::exactlyEqual (a, b);
}

class AppLogicTests final : public juce::UnitTest
{
public:
    AppLogicTests() : juce::UnitTest ("AppLogic", "AppLogic") {}

    void runTest() override
    {
        runSanitizeTests();
        runMicSettingsTests();
        runDeEssSettingsTests();
        runTalkboxRangeTests();
        runEqInputTests();
        runEqPresetTests();
        runPresetFromIdTests();
        runConnectionMonitorTests();
        runStatsLogTests();
    }

private:
    // ディエッサー（T-019、D-029）。キー deEssEnabled / deEssHz / deEssMaxDb。キーなし = OFF・既定値（3400 Hz・6.0 dB）、範囲は2000〜9000 Hz・0〜12 dB。
    // 数値欄（EqField::DeEssHz / DeEssMaxDb）の入力解釈・表示・刻みもここで確かめる（design.md 10.3節）。
    void runDeEssSettingsTests()
    {
        using vc::EqField;

        beginTest ("DeEss設定: 既定値（OFF・3400 Hz・6.0 dB）。キーがなくても、SavedSettings・AtomicParamsの既定も同じ");
        {
            const auto s = vc::loadSettings (juce::PropertySet());
            expect (! s.deEssEnabled, "キーなし = OFF");
            expectEquals (s.deEssHz, 3400.0f);
            expectEquals (s.deEssMaxDb, 6.0f);
            expectEquals (vc::kDeEssDefaultHz, 3400.0f);
            expectEquals (vc::kDeEssDefaultMaxDb, 6.0f);
            expectEquals (vc::kDeEssMinHz, 2000.0f);
            expectEquals (vc::kDeEssMaxHz, 9000.0f);
            expectEquals (vc::kDeEssMaxDbLimit, 12.0f);

            const vc::SavedSettings defaults;
            expect (! defaults.deEssEnabled);
            expectEquals (defaults.deEssHz, 3400.0f);
            expectEquals (defaults.deEssMaxDb, 6.0f);

            const vc::AtomicParams atomics;
            expect (! atomics.deEssEnabled.load());
            expectEquals (atomics.deEssHz.load(), 3400.0f);
            expectEquals (atomics.deEssMaxDb.load(), 6.0f);
        }

        beginTest ("DeEss設定: 保存→読み込みの往復が一致し、キー名は deEssEnabled / deEssHz / deEssMaxDb。OFFでも値は保持される");
        {
            vc::SavedSettings s;
            s.deEssEnabled = true;
            s.deEssHz = 5234.5f;
            s.deEssMaxDb = 9.5f;

            juce::PropertySet props;
            vc::storeMicSettings (props, s);
            expect (props.containsKey ("deEssEnabled") && props.containsKey ("deEssHz") && props.containsKey ("deEssMaxDb"), "キー名");
            const auto out = vc::loadSettings (props);
            expect (out.deEssEnabled);
            expectEquals (out.deEssHz, 5234.5f);
            expectEquals (out.deEssMaxDb, 9.5f);

            s.deEssEnabled = false; // OFFにしても、値はそのまま残る
            vc::storeMicSettings (props, s);
            const auto off = vc::loadSettings (props);
            expect (! off.deEssEnabled);
            expectEquals (off.deEssHz, 5234.5f);
            expectEquals (off.deEssMaxDb, 9.5f);

            juce::PropertySet defaultsProps;
            vc::storeMicSettings (defaultsProps, vc::SavedSettings());
            const auto def = vc::loadSettings (defaultsProps);
            expect (! def.deEssEnabled);
            expectEquals (def.deEssHz, 3400.0f);
            expectEquals (def.deEssMaxDb, 6.0f);
        }

        beginTest ("DeEss設定: 範囲外は端へ、nan/inf/不正な文字列は既定、floatを超える巨大値は端へ（読込とsanitizeの両方）");
        {
            const auto load = [] (const char* hz, const char* db)
            {
                juce::PropertySet p;
                p.setValue ("deEssHz", hz);
                p.setValue ("deEssMaxDb", db);
                return vc::loadSettings (p);
            };

            expectEquals (load ("100", "50").deEssHz, 2000.0f, "周波数の下限");
            expectEquals (load ("100", "50").deEssMaxDb, 12.0f, "強さの上限");
            expectEquals (load ("50000", "-3").deEssHz, 9000.0f, "周波数の上限");
            expectEquals (load ("50000", "-3").deEssMaxDb, 0.0f, "強さの下限");
            expectEquals (load ("nan", "inf").deEssHz, 3400.0f, "nanは既定");
            expectEquals (load ("nan", "inf").deEssMaxDb, 6.0f, "infは既定");
            expectEquals (load ("abc", "-inf").deEssMaxDb, 6.0f, "-infは既定");
            expectEquals (load ("1e300", "1e300").deEssHz, 9000.0f, "巨大値は端");
            expectEquals (load ("-1e300", "-1e300").deEssMaxDb, 0.0f, "巨大な負値は端");

            vc::SavedSettings bad;
            bad.deEssHz = std::numeric_limits<float>::quiet_NaN();
            bad.deEssMaxDb = std::numeric_limits<float>::infinity();
            expectEquals (vc::sanitize (bad).deEssHz, 3400.0f, "sanitize: NaNは既定");
            expectEquals (vc::sanitize (bad).deEssMaxDb, 6.0f, "sanitize: Infは既定");
            bad.deEssHz = 1.0f;
            bad.deEssMaxDb = 99.0f;
            expectEquals (vc::sanitize (bad).deEssHz, 2000.0f, "sanitize: 範囲外は端");
            expectEquals (vc::sanitize (bad).deEssMaxDb, 12.0f, "sanitize: 範囲外は端");

            expectEquals (vc::sanitizeDeEssHz (-std::numeric_limits<float>::infinity()), 3400.0f);
            expectEquals (vc::sanitizeDeEssMaxDb (std::numeric_limits<float>::quiet_NaN()), 6.0f);
        }

        beginTest ("DeEss設定: 真偽値（deEssEnabled）。PropertySetの規則（整数として0以外がON）。0・空・数値でない文字列はOFF");
        {
            for (const auto& [text, expected] : std::initializer_list<std::pair<const char*, bool>> { { "1", true }, { "2", true }, { "0", false }, { "abc", false }, { "", false } })
            {
                juce::PropertySet p;
                p.setValue ("deEssEnabled", text);
                expect (vc::loadSettings (p).deEssEnabled == expected, juce::String ("deEssEnabled = \"") + text + "\"");
            }
        }

        beginTest ("DeEss数値欄: 中心周波数の入力（k付き・単位付き・全角・丸め・範囲 2000〜9000 Hz）");
        {
            const auto parse = [] (EqField f, const char* utf8) { return vc::parseEqInput (f, juce::String::fromUTF8 (utf8)); };
            const auto expectValue = [this] (const std::optional<float>& got, float want, const juce::String& label)
            {
                expect (got.has_value(), label + " が読めなかった");

                if (got.has_value())
                    expectWithinAbsoluteError (*got, want, 0.0001f, label);
            };

            expectValue (parse (EqField::DeEssHz, "3400"), 3400.0f, "3400");
            expectValue (parse (EqField::DeEssHz, "3.4k"), 3400.0f, "3.4k");
            expectValue (parse (EqField::DeEssHz, "4 kHz"), 4000.0f, "4 kHz");
            expectValue (parse (EqField::DeEssHz, "３４００Ｈｚ"), 3400.0f, "全角");
            expectValue (parse (EqField::DeEssHz, "3400.6"), 3401.0f, "1 Hzへ丸め");
            expectValue (parse (EqField::DeEssHz, "100"), 2000.0f, "下限");
            expectValue (parse (EqField::DeEssHz, "20k"), 9000.0f, "上限");
            expect (! parse (EqField::DeEssHz, "abc").has_value(), "数値でない入力はnullopt");
            expect (! parse (EqField::DeEssMaxDb, "").has_value(), "空はnullopt");

            expectEquals (vc::formatEqValue (EqField::DeEssHz, 3400.0f), juce::String ("3400 Hz"));
            expectEquals (vc::formatEqValue (EqField::DeEssHz, 2000.4f), juce::String ("2000 Hz"));
        }

        beginTest ("DeEss数値欄: 強さの入力（符号なしの表示・0.5 dB刻みへ丸め・範囲 0〜12 dB・刻み）");
        {
            const auto parse = [] (const char* utf8) { return vc::parseEqInput (EqField::DeEssMaxDb, juce::String::fromUTF8 (utf8)); };
            const auto expectValue = [this] (const std::optional<float>& got, float want, const juce::String& label)
            {
                expect (got.has_value(), label + " が読めなかった");

                if (got.has_value())
                    expectWithinAbsoluteError (*got, want, 0.0001f, label);
            };

            expectValue (parse ("6"), 6.0f, "6");
            expectValue (parse ("6.0 dB"), 6.0f, "単位つき");
            expectValue (parse ("４．５"), 4.5f, "全角");
            expectValue (parse ("4.3"), 4.5f, "0.5 dB刻みへ丸め（4.3 → 4.5）");
            expectValue (parse ("4.2"), 4.0f, "0.5 dB刻みへ丸め（4.2 → 4.0）");
            expectValue (parse ("-5"), 0.0f, "負は下限0");
            expectValue (parse ("99"), 12.0f, "上限12");

            expectEquals (vc::formatEqValue (EqField::DeEssMaxDb, 6.0f), juce::String ("6.0 dB"));
            expectEquals (vc::formatEqValue (EqField::DeEssMaxDb, 0.0f), juce::String ("0.0 dB"));
            expectEquals (vc::formatEqValue (EqField::DeEssMaxDb, 12.0f), juce::String ("12.0 dB"));
            expectEquals (vc::formatEqValue (EqField::DeEssMaxDb, 4.5f), juce::String ("4.5 dB"));

            // ホイール・矢印キー: ±0.5 dB、端で止まる。
            expectEquals (vc::stepEqValue (EqField::DeEssMaxDb, 6.0f, 1), 6.5f);
            expectEquals (vc::stepEqValue (EqField::DeEssMaxDb, 6.0f, -1), 5.5f);
            expectEquals (vc::stepEqValue (EqField::DeEssMaxDb, 12.0f, 1), 12.0f);
            expectEquals (vc::stepEqValue (EqField::DeEssMaxDb, 0.0f, -1), 0.0f);

            // 中心周波数: 1/12オクターブ（丸めた結果が変わらなければ1 Hz）。端で止まる。
            expectEquals (vc::stepEqValue (EqField::DeEssHz, 3400.0f, 1), 3602.0f);
            expectEquals (vc::stepEqValue (EqField::DeEssHz, 3400.0f, -1), 3209.0f);
            expectEquals (vc::stepEqValue (EqField::DeEssHz, 9000.0f, 1), 9000.0f);
            expectEquals (vc::stepEqValue (EqField::DeEssHz, 2000.0f, -1), 2000.0f);
        }
    }

    // トークボックスの音域（D-028）。設定ファイルのキー `talkboxRange` = low|high。キーなし・不正値は既定のlow。
    void runTalkboxRangeTests()
    {
        beginTest ("TalkboxRange: 名前・識別子・既定値（低 = low、高 = high。既定は低）");
        {
            expectEquals (juce::String (vc::talkboxRangeId (vc::TalkboxRange::Low)), juce::String ("low"));
            expectEquals (juce::String (vc::talkboxRangeId (vc::TalkboxRange::High)), juce::String ("high"));
            expectEquals (vc::talkboxRangeDisplayName (vc::TalkboxRange::Low), juce::String::fromUTF8 ("低"));
            expectEquals (vc::talkboxRangeDisplayName (vc::TalkboxRange::High), juce::String::fromUTF8 ("高"));
            expect (vc::SavedSettings().talkboxRange == vc::TalkboxRange::Low, "SavedSettings default is not low");
            expectEquals (vc::AtomicParams().talkboxRange.load(), (int) vc::TalkboxRange::Low);
            expectEquals ((int) vc::TalkboxRange::Low, 0);
            expectEquals ((int) vc::TalkboxRange::High, 1); // AtomicParams::talkboxRangeのint値（Engineが読む）

            for (const int bad : { -1, 2, 7, 1000 })
                expect (vc::talkboxRangeFromInt (bad) == vc::TalkboxRange::Low, "talkboxRangeFromInt (" + juce::String (bad) + ") is not low");

            expect (vc::talkboxRangeFromInt (1) == vc::TalkboxRange::High && vc::talkboxRangeFromInt (0) == vc::TalkboxRange::Low, "talkboxRangeFromInt 0/1");
        }

        beginTest ("TalkboxRange: 保存（キー talkboxRange = low|high）→ 読み込みの往復、キーなし・不正値は低、大文字小文字は区別しない");
        {
            for (const auto range : { vc::TalkboxRange::Low, vc::TalkboxRange::High })
            {
                juce::PropertySet props;
                vc::storeTalkboxRange (props, range);
                expectEquals (props.getValue ("talkboxRange"), juce::String (range == vc::TalkboxRange::High ? "high" : "low"));
                expect (vc::loadSettings (props).talkboxRange == range, "round trip failed");
            }

            // キーなし
            expect (vc::loadSettings (juce::PropertySet()).talkboxRange == vc::TalkboxRange::Low, "missing key is not low");

            // 不正値・手編集（大文字小文字・空白・数値・nan）
            for (const char* text : { "", "mid", "1", "0", "nan", "highest", "高", " high" })
            {
                juce::PropertySet props;
                props.setValue ("talkboxRange", text);
                expect (vc::loadSettings (props).talkboxRange == vc::TalkboxRange::Low, juce::String ("invalid value is not low: ") + text);
            }

            for (const char* text : { "high", "HIGH", "High" })
            {
                juce::PropertySet props;
                props.setValue ("talkboxRange", text);
                expect (vc::loadSettings (props).talkboxRange == vc::TalkboxRange::High, juce::String ("not high: ") + text);
            }

            // sanitize: 不正なenum値（int経由の破損）は低。ほかの項目に影響しない。
            vc::SavedSettings s;
            s.talkboxRange = static_cast<vc::TalkboxRange> (7);
            s.pitch = 5;
            expect (vc::sanitize (s).talkboxRange == vc::TalkboxRange::Low, "sanitize did not fix an invalid range");
            expectEquals (vc::sanitize (s).pitch, 5);
            s.talkboxRange = vc::TalkboxRange::High;
            expect (vc::sanitize (s).talkboxRange == vc::TalkboxRange::High, "sanitize changed a valid range");

            // 音域は、ほかの設定（プリセット・マイク処理）の保存を妨げず、マイク処理の保存（storeMicSettings）で消えない。
            juce::PropertySet props;
            vc::storeTalkboxRange (props, vc::TalkboxRange::High);
            props.setValue ("preset", "talkbox");
            vc::storeMicSettings (props, vc::SavedSettings());
            const auto loaded = vc::loadSettings (props);
            expect (loaded.talkboxRange == vc::TalkboxRange::High && loaded.preset == vc::Preset::Talkbox, "range lost when other settings are stored");
        }
    }

    void runSanitizeTests()
    {
        beginTest ("sanitize: 範囲内の値はそのまま");
        {
            vc::SavedSettings s;
            s.gainDb = 3.0f;
            s.pitch = -5;
            s.reverb = 0.4f;

            const auto out = vc::sanitize (s);
            expectEquals (out.gainDb, 3.0f);
            expectEquals (out.pitch, -5);
            expectEquals (out.reverb, 0.4f);
        }

        beginTest ("sanitize: ゲイン±100dBは±20dBへ丸められる");
        {
            vc::SavedSettings s;
            s.gainDb = 100.0f;
            expectEquals (vc::sanitize (s).gainDb, 20.0f);

            s.gainDb = -100.0f;
            expectEquals (vc::sanitize (s).gainDb, -20.0f);
        }

        // 層1ピッチの範囲は±24半音（D-027。以前は±12）。値は定数ではなく数字で書く（定数の取り違えを検出するため）。
        beginTest ("sanitize: ピッチ±50は±24半音へ丸められ、整数のまま。±24以内（±12超を含む）はそのまま");
        {
            vc::SavedSettings s;
            s.pitch = 50;
            expectEquals (vc::sanitize (s).pitch, 24);

            s.pitch = -50;
            expectEquals (vc::sanitize (s).pitch, -24);

            s.pitch = 25;
            expectEquals (vc::sanitize (s).pitch, 24);

            s.pitch = -25;
            expectEquals (vc::sanitize (s).pitch, -24);

            for (const int keep : { 24, 13, 12, 0, -12, -13, -24 })
            {
                s.pitch = keep;
                expectEquals (vc::sanitize (s).pitch, keep);
            }

            expectEquals (vc::kMaxLayer1PitchSemitones, 24);
        }

        beginTest ("sanitize: リバーブ2.0/-1は0〜1の端へ丸められる");
        {
            vc::SavedSettings s;
            s.reverb = 2.0f;
            expectEquals (vc::sanitize (s).reverb, 1.0f);

            s.reverb = -1.0f;
            expectEquals (vc::sanitize (s).reverb, 0.0f);
        }

        beginTest ("sanitize: gainDb/reverbがNaN/Infなら初期値へ丸められる（レビュー指摘2）");
        {
            const float nan = std::numeric_limits<float>::quiet_NaN();
            const float inf = std::numeric_limits<float>::infinity();

            vc::SavedSettings s;
            s.gainDb = nan;
            s.reverb = 0.4f;
            auto out = vc::sanitize (s);
            expect (std::isfinite (out.gainDb), "gainDb=NaNが有限値に丸められていない");
            expectEquals (out.gainDb, 0.0f);

            s = vc::SavedSettings();
            s.gainDb = inf;
            out = vc::sanitize (s);
            expect (std::isfinite (out.gainDb), "gainDb=+Infが有限値に丸められていない");
            expectEquals (out.gainDb, 0.0f);

            s = vc::SavedSettings();
            s.reverb = -inf;
            out = vc::sanitize (s);
            expect (std::isfinite (out.reverb), "reverb=-Infが有限値に丸められていない");
            expectEquals (out.reverb, 0.0f);

            s = vc::SavedSettings();
            s.gainDb = nan;
            s.reverb = nan;
            out = vc::sanitize (s);
            expect (std::isfinite (out.gainDb) && std::isfinite (out.reverb),
                    "gainDb/reverbが同時にNaNのとき有限値に丸められていない");
        }

        beginTest ("sanitize: キーがない場合(初期値のSavedSettings)は初期値のまま");
        {
            const vc::SavedSettings defaults;
            const auto out = vc::sanitize (defaults);
            expectEquals (out.gainDb, 0.0f);
            expectEquals (out.pitch, 0);
            expectEquals (out.reverb, 0.0f);
            expect (out.preset == vc::Preset::Normal);
            expect (out.enabled == true);
            expect (out.trayNoticeShown == false);
        }
    }

    // docs/plan.md 8.3 T-013「テスト AppLogic」: マイク処理（ノイズ除去・EQ）の設定の丸め・キーなし・往復。
    void runMicSettingsTests()
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();

        beginTest ("MicSettings: 範囲外（背景2.0/-1、周波数5/50000、ゲイン±100、Q 0/100）は範囲の端へ丸められる");
        {
            vc::SavedSettings s;
            s.nrBackground = 2.0f;
            s.nrImpact = 5.0f;
            s.nearThresholdDb = 0.0f;
            s.eqBands[0].hz = 5.0f;      s.eqBands[0].gainDb = 100.0f;  s.eqBands[0].q = 0.0f;
            s.eqBands[1].hz = 50000.0f;  s.eqBands[1].gainDb = -100.0f; s.eqBands[1].q = 100.0f;
            auto out = vc::sanitize (s);
            expectEquals (out.nrBackground, 1.0f);
            expectEquals (out.nrImpact, 1.0f);
            expectEquals (out.nearThresholdDb, -15.0f);
            expectEquals (out.eqBands[0].hz, 20.0f);
            expectEquals (out.eqBands[0].gainDb, 18.0f);
            expectEquals (out.eqBands[0].q, 0.1f);
            expectEquals (out.eqBands[1].hz, 20000.0f);
            expectEquals (out.eqBands[1].gainDb, -18.0f);
            expectEquals (out.eqBands[1].q, 10.0f);

            s = vc::SavedSettings();
            s.nrBackground = -1.0f;
            s.nrImpact = -0.5f;
            out = vc::sanitize (s);
            expectEquals (out.nrBackground, 0.0f);
            expectEquals (out.nrImpact, 0.0f);
        }

        beginTest ("MicSettings: NaN/Infは、そのバンド・項目の初期値になる");
        {
            vc::SavedSettings s;
            s.nrBackground = nan;
            s.nrImpact = inf;
            s.nearThresholdDb = inf;
            s.eqBands[2].hz = nan;
            s.eqBands[2].gainDb = inf;
            s.eqBands[2].q = -inf;
            s.eqBands[4].hz = -inf;

            const auto out = vc::sanitize (s);
            expectEquals (out.nrBackground, vc::kNrBackgroundDefault);
            expectEquals (out.nrImpact, vc::kNrImpactDefault);
            expectEquals (out.nearThresholdDb, vc::kNearThresholdDefaultDb);
            expectEquals (out.eqBands[2].hz, vc::kEqDefaults[2].hz);
            expectEquals (out.eqBands[2].gainDb, vc::kEqDefaults[2].gainDb);
            expectEquals (out.eqBands[2].q, vc::kEqDefaults[2].q);
            expectEquals (out.eqBands[4].hz, vc::kEqDefaults[4].hz);
        }

        beginTest ("MicSettings: 設定ファイルの値が文字列のnan/inf/不正でも、初期値になる（有限値だけがAtomicParamsへ渡る）");
        {
            juce::PropertySet props;
            props.setValue ("nrBackground", "nan");
            props.setValue ("nrImpact", "inf");
            props.setValue (vc::eqBandKey (2, "Hz"), "nan");
            props.setValue (vc::eqBandKey (2, "GainDb"), "-inf");
            props.setValue (vc::eqBandKey (2, "Q"), "abc");

            const auto s = vc::loadSettings (props);
            expect (std::isfinite (s.nrBackground) && std::isfinite (s.nrImpact));
            expectEquals (s.nrBackground, vc::kNrBackgroundDefault);
            expectEquals (s.nrImpact, vc::kNrImpactDefault);

            // Qは"abc"を数値0として読み、範囲の下端へ丸められる（不正な文字列を有効な値として扱わないための下限）。
            expectEquals (s.eqBands[2].hz, vc::kEqDefaults[2].hz);
            expectEquals (s.eqBands[2].gainDb, vc::kEqDefaults[2].gainDb);
            expect (s.eqBands[2].q >= vc::kEqMinQ && s.eqBands[2].q <= vc::kEqMaxQ);
        }

        beginTest ("MicSettings: 設定ファイルの有限な巨大値（floatの範囲外を含む）は、初期値ではなく範囲の端へ丸められる");
        {
            juce::PropertySet props;
            props.setValue ("nrBackground", "9e99");
            props.setValue ("nrImpact", "-1e300");
            props.setValue ("gainDb", "3.5e38");
            props.setValue ("reverb", "1e300");
            props.setValue (vc::eqBandKey (0, "Hz"), "1e300");
            props.setValue (vc::eqBandKey (0, "GainDb"), "-9e99");
            props.setValue (vc::eqBandKey (0, "Q"), "3.5e38");
            props.setValue (vc::eqBandKey (1, "Hz"), "-1e300");
            props.setValue (vc::eqBandKey (1, "Q"), "-9e99");
            props.setValue (vc::eqBandKey (2, "Hz"), "1e400");

            const auto s = vc::loadSettings (props);
            expectEquals (s.nrBackground, 1.0f);
            expectEquals (s.nrImpact, 0.0f);
            expectEquals (s.gainDb, 20.0f);
            expectEquals (s.reverb, 1.0f);
            expectEquals (s.eqBands[0].hz, 20000.0f);
            expectEquals (s.eqBands[0].gainDb, -18.0f);
            expectEquals (s.eqBands[0].q, 10.0f);
            expectEquals (s.eqBands[1].hz, 20.0f);
            expectEquals (s.eqBands[1].q, 0.1f);
            expectEquals (s.eqBands[2].hz, 20000.0f); // 1e400（doubleでもinfになる値）も端へ

            // 非有限（inf・nan）は従来どおり初期値。
            props.setValue ("nrBackground", "inf");
            props.setValue (vc::eqBandKey (0, "Hz"), "-inf");
            const auto t = vc::loadSettings (props);
            expectEquals (t.nrBackground, vc::kNrBackgroundDefault);
            expectEquals (t.eqBands[0].hz, vc::kEqDefaults[0].hz);
        }

        beginTest ("MicSettings: 無効なEqTypeの整数値はsanitizeで初期値のタイプになる");
        {
            vc::SavedSettings s;
            s.eqBands[1].type = static_cast<vc::EqType> (99);
            s.eqBands[3].type = static_cast<vc::EqType> (-1);
            const auto out = vc::sanitize (s);
            expect (out.eqBands[1].type == vc::kEqDefaults[1].type);
            expect (out.eqBands[3].type == vc::kEqDefaults[3].type);
            expect (out.eqBands[0].type == vc::kEqDefaults[0].type, "有効なタイプは変えない");
        }

        beginTest ("MicSettings: タイプ名（eqTypeId / eqTypeFromId）");
        {
            const char* ids[] = { "peak", "lowshelf", "highshelf", "lowcut", "highcut" };
            const vc::EqType types[] = { vc::EqType::Peak, vc::EqType::LowShelf, vc::EqType::HighShelf,
                                         vc::EqType::LowCut, vc::EqType::HighCut };

            for (int i = 0; i < 5; ++i)
            {
                expectEquals (juce::String (vc::eqTypeId (types[i])), juce::String (ids[i]));
                expect (vc::eqTypeFromId (ids[i]) == types[i]);
            }

            expect (vc::eqTypeFromId ("HighShelf") == vc::EqType::HighShelf, "大文字小文字は区別しない");
            expect (vc::eqTypeFromId ("notch") == vc::EqType::Peak, "不明な名前はpeak");
            expect (vc::eqTypeFromId ({}) == vc::EqType::Peak);

            juce::PropertySet props;
            props.setValue (vc::eqBandKey (0, "Type"), "unknown");
            expect (vc::loadSettings (props).eqBands[0].type == vc::EqType::Peak, "キーはあるが不明なタイプ名はpeak（初期値のlowshelfではない）");
        }

        beginTest ("MicSettings: キーがない場合は初期値（ノイズ除去OFF・EQ OFF・背景65%・インパクト15%・kEqDefaults）");
        {
            const juce::PropertySet empty;
            const auto s = vc::loadSettings (empty);
            expect (! s.nrEnabled);
            expectEquals (s.nrBackground, 0.65f);
            expectEquals (s.nrImpact, 0.15f);
            expectEquals (s.nearThresholdDb, -60.0f);
            expect (! s.eqEnabled);

            for (size_t i = 0; i < vc::kEqDefaults.size(); ++i)
            {
                expect (s.eqBands[i].on == vc::kEqDefaults[i].on);
                expect (s.eqBands[i].type == vc::kEqDefaults[i].type);
                expectEquals (s.eqBands[i].hz, vc::kEqDefaults[i].hz);
                expectEquals (s.eqBands[i].gainDb, vc::kEqDefaults[i].gainDb);
                expectEquals (s.eqBands[i].q, vc::kEqDefaults[i].q);
            }

            const vc::SavedSettings defaults;
            expect (! defaults.nrEnabled && ! defaults.eqEnabled); // D-020: 初回起動時はOFF
            expectEquals (s.eqOutputGainDb, vc::kEqOutputGainDefaultDb, "キーがなければ出力ゲインは既定（A2の値）");
            expectEquals (s.eqOutputGainDb, 2.0f, "既定は+2.0 dB");
            expectEquals (defaults.eqOutputGainDb, 2.0f, "SavedSettingsの既定も+2.0 dB");
            expectEquals (vc::AtomicParams().eqOutputGainDb.load(), 2.0f, "AtomicParamsの既定も+2.0 dB");
        }

        beginTest ("MicSettings: eqOutputGainDb（保存・往復・範囲外は端へ・非有限は既定の+2.0 dB）");
        {
            juce::PropertySet props;
            vc::SavedSettings s;
            s.eqOutputGainDb = -3.5f;
            vc::storeMicSettings (props, s);
            expect (props.containsKey ("eqOutputGainDb"), "キー名eqOutputGainDb");
            expectEquals (vc::loadSettings (props).eqOutputGainDb, -3.5f, "往復");

            const auto load = [&] (const char* value)
            {
                juce::PropertySet p;
                p.setValue ("eqOutputGainDb", value);
                return vc::loadSettings (p).eqOutputGainDb;
            };

            expectEquals (load ("99"), 12.0f, "範囲外（上）は+12へ");
            expectEquals (load ("-99"), -12.0f, "範囲外（下）は-12へ");
            expectEquals (load ("1e300"), 12.0f, "巨大値は端へ");
            expectEquals (load ("1e400"), 12.0f, "オーバーフローは符号の側の端へ");
            expectEquals (load ("nan"), 2.0f, "nanは既定の+2.0 dB");
            expectEquals (load ("inf"), 2.0f, "infは既定の+2.0 dB");

            vc::SavedSettings bad;
            bad.eqOutputGainDb = std::numeric_limits<float>::quiet_NaN();
            expectEquals (vc::sanitize (bad).eqOutputGainDb, 2.0f, "sanitize: NaNは既定の+2.0 dB");
            bad.eqOutputGainDb = std::numeric_limits<float>::infinity();
            expectEquals (vc::sanitize (bad).eqOutputGainDb, 2.0f, "sanitize: Infは既定の+2.0 dB");
            bad.eqOutputGainDb = 50.0f;
            expectEquals (vc::sanitize (bad).eqOutputGainDb, 12.0f, "sanitize: 範囲外は端へ");
            bad.eqOutputGainDb = -50.0f;
            expectEquals (vc::sanitize (bad).eqOutputGainDb, -12.0f, "sanitize: 範囲外は端へ");
        }

        beginTest ("MicSettings: 保存→読み込みの往復が一致する（EQ 25項目＋ON/OFF＋ノイズ除去3項目）");
        {
            vc::SavedSettings s;
            s.nrEnabled = true;
            s.nrBackground = 0.35f;
            s.nrImpact = 0.8f;
            s.nearThresholdDb = -37.0f;
            s.eqEnabled = true;
            s.eqBands[0] = { false, vc::EqType::HighCut,   16000.0f, -3.5f, 0.55f };
            s.eqBands[1] = { true,  vc::EqType::LowCut,       80.0f,  2.0f, 1.25f };
            s.eqBands[2] = { true,  vc::EqType::HighShelf,  2345.6f, 12.3f, 9.99f };
            s.eqBands[3] = { false, vc::EqType::LowShelf,     123.4f, -18.0f, 0.1f };
            s.eqBands[4] = { true,  vc::EqType::Peak,       19999.0f, 18.0f, 3.14f };

            juce::PropertySet props;
            vc::storeMicSettings (props, s);
            const auto out = vc::loadSettings (props);

            expect (out.nrEnabled == s.nrEnabled);
            expectEquals (out.nrBackground, s.nrBackground);
            expectEquals (out.nrImpact, s.nrImpact);
            expectEquals (out.nearThresholdDb, s.nearThresholdDb);
            expect (out.eqEnabled == s.eqEnabled);

            for (size_t i = 0; i < s.eqBands.size(); ++i)
            {
                const auto label = "band" + juce::String ((int) i + 1);
                expect (out.eqBands[i].on == s.eqBands[i].on, label + " on");
                expect (out.eqBands[i].type == s.eqBands[i].type, label + " type");
                expectEquals (out.eqBands[i].hz, s.eqBands[i].hz, label + " hz");
                expectEquals (out.eqBands[i].gainDb, s.eqBands[i].gainDb, label + " gainDb");
                expectEquals (out.eqBands[i].q, s.eqBands[i].q, label + " q");
            }

            // 設定ファイルのキー名（plan.md 8.3）。
            expectEquals (props.getValue ("eqBand2Type"), juce::String ("lowcut"));
            expectEquals (props.getValue ("eqBand5Type"), juce::String ("peak"));
            expect (props.containsKey ("nrEnabled") && props.containsKey ("nrBackground") && props.containsKey ("nrImpact")
                    && props.containsKey ("eqEnabled") && props.containsKey ("eqBand3GainDb") && props.containsKey ("eqBand1Q"));
        }

        beginTest ("MicSettings: 既定の設定（kEqDefaults・OFF）も往復で一致する");
        {
            juce::PropertySet props;
            vc::storeMicSettings (props, vc::SavedSettings());
            const auto out = vc::loadSettings (props);
            expect (! out.nrEnabled && ! out.eqEnabled);
            expectEquals (out.nrBackground, vc::kNrBackgroundDefault);

            for (size_t i = 0; i < vc::kEqDefaults.size(); ++i)
            {
                expectEquals (out.eqBands[i].hz, vc::kEqDefaults[i].hz);
                expectEquals (out.eqBands[i].q, vc::kEqDefaults[i].q);
                expect (out.eqBands[i].type == vc::kEqDefaults[i].type && out.eqBands[i].on == vc::kEqDefaults[i].on);
            }
        }
    }

    // docs/design.md 10.3節「数値欄」: 入力の解釈・表示形式・ホイールと矢印キーの刻み（UIから切り出した純粋関数）。
    void runEqInputTests()
    {
        using vc::EqField;

        auto parse = [] (EqField f, const char* utf8) { return vc::parseEqInput (f, juce::String::fromUTF8 (utf8)); };
        auto expectValue = [this] (const std::optional<float>& got, float want, const juce::String& label)
        {
            expect (got.has_value(), label + " が読めなかった");

            if (got.has_value())
                expectWithinAbsoluteError (*got, want, 0.0001f, label);
        };

        beginTest ("EQ数値欄の入力: 周波数（k付き・単位付き・全角・丸め・範囲外）");
        {
            expectValue (parse (EqField::Hz, "1000"), 1000.0f, "1000");
            expectValue (parse (EqField::Hz, "1.2k"), 1200.0f, "1.2k");
            expectValue (parse (EqField::Hz, "1.2K"), 1200.0f, "1.2K");
            expectValue (parse (EqField::Hz, "\xEF\xBC\x91\xEF\xBC\x8E\xEF\xBC\x92\xEF\xBD\x8B"), 1200.0f, "全角 １．２ｋ");
            expectValue (parse (EqField::Hz, "1200 Hz"), 1200.0f, "1200 Hz");
            expectValue (parse (EqField::Hz, "1.2 kHz"), 1200.0f, "1.2 kHz");
            expectValue (parse (EqField::Hz, "\xEF\xBC\x91\xEF\xBC\x92\xEF\xBC\x90\xEF\xBC\x90\xEF\xBC\xA8\xEF\xBD\x9A"), 1200.0f, "全角 １２００Ｈｚ");
            expectValue (parse (EqField::Hz, "  80  "), 80.0f, "前後の空白");
            expectValue (parse (EqField::Hz, "1234.6"), 1235.0f, "1234.6は1Hzへ丸め");
            expectValue (parse (EqField::Hz, "5"), 20.0f, "5は下端へ");
            expectValue (parse (EqField::Hz, "50000"), 20000.0f, "50000は上端へ");
            expectValue (parse (EqField::Hz, "99999k"), 20000.0f, "99999kは上端へ");
            expectValue (parse (EqField::Hz, "-5"), 20.0f, "負数は下端へ");
        }

        beginTest ("EQ数値欄の入力: ゲインとQ（符号・全角・丸め・範囲外）");
        {
            expectValue (parse (EqField::GainDb, "+3"), 3.0f, "+3");
            expectValue (parse (EqField::GainDb, "-4.5 dB"), -4.5f, "-4.5 dB");
            expectValue (parse (EqField::GainDb, "\xEF\xBC\x8D\xEF\xBC\x94\xEF\xBC\x8E\xEF\xBC\x95"), -4.5f, "全角 －４．５");
            expectValue (parse (EqField::GainDb, "\xEF\xBC\x8B\xEF\xBC\x93\xEF\xBC\x8E\xEF\xBC\x95\xEF\xBD\x84\xEF\xBC\xA2"), 3.5f, "全角 ＋３．５ｄＢ");
            expectValue (parse (EqField::GainDb, "\xE2\x88\x92" "2"), -2.0f, "U+2212のマイナス");
            expectValue (parse (EqField::GainDb, "1.26"), 1.3f, "0.1へ丸め");
            expectValue (parse (EqField::GainDb, "100"), 18.0f, "100は上端へ");
            expectValue (parse (EqField::GainDb, "-100"), -18.0f, "-100は下端へ");
            expectValue (parse (EqField::Q, "0.71"), 0.71f, "0.71");
            expectValue (parse (EqField::Q, "0.714"), 0.71f, "0.01へ丸め");
            expectValue (parse (EqField::Q, "0"), 0.1f, "0は下端へ");
            expectValue (parse (EqField::Q, "100"), 10.0f, "100は上端へ");

            // 出力ゲイン（T-016）: 表示と丸めはゲインと同じ、範囲だけ±12 dB。
            expectValue (parse (EqField::OutputGainDb, "+2"), 2.0f, "出力ゲイン +2");
            expectValue (parse (EqField::OutputGainDb, "-3.45 dB"), -3.5f, "出力ゲイン -3.45 dB（0.1へ丸め）");
            expectValue (parse (EqField::OutputGainDb, "18"), 12.0f, "出力ゲイン 18は上端12へ");
            expectValue (parse (EqField::OutputGainDb, "-100"), -12.0f, "出力ゲイン -100は下端-12へ");
        }

        beginTest ("EQ数値欄の入力: 数値として読めない入力はnullopt（呼び出し側が元の値へ戻す）");
        {
            for (const char* bad : { "", "   ", "abc", "Hz", "k", "-", "+", ".", "1..2", "1.2.3", "1e3", "0x10", "12ab", "1k2", "1,000", "--5", "5-" })
            {
                expect (! parse (EqField::Hz, bad).has_value(), juce::String ("Hz: ") + bad);
                expect (! parse (EqField::GainDb, bad).has_value(), juce::String ("GainDb: ") + bad);
                expect (! parse (EqField::Q, bad).has_value(), juce::String ("Q: ") + bad);
            }

            // 長い入力は不正（33文字以上）。32文字までは解釈する。
            expect (! parse (EqField::Hz, juce::String::repeatedString ("1", 33).toRawUTF8()).has_value(), "33文字は不正");
            expect (! parse (EqField::Q, juce::String::repeatedString ("1", 100000).toRawUTF8()).has_value(), "10万文字は不正（時間もかからない）");
            expect (parse (EqField::Hz, juce::String::repeatedString ("0", 31).toRawUTF8()).has_value(), "31文字は解釈する");

            expect (! parse (EqField::GainDb, "1k").has_value(), "kは周波数だけ");
            expect (! parse (EqField::Q, "1k").has_value(), "kは周波数だけ");
        }

        beginTest ("EQ数値欄の表示形式");
        {
            expectEquals (vc::formatEqValue (EqField::Hz, 1200.0f), juce::String ("1200 Hz"));
            expectEquals (vc::formatEqValue (EqField::Hz, 80.4f), juce::String ("80 Hz"));
            expectEquals (vc::formatEqValue (EqField::Hz, 20000.0f), juce::String ("20000 Hz"));
            expectEquals (vc::formatEqValue (EqField::GainDb, 3.0f), juce::String ("+3.0 dB"));
            expectEquals (vc::formatEqValue (EqField::GainDb, 0.0f), juce::String ("0.0 dB"));
            expectEquals (vc::formatEqValue (EqField::GainDb, -4.5f), juce::String ("-4.5 dB"));
            expectEquals (vc::formatEqValue (EqField::GainDb, -0.04f), juce::String ("0.0 dB"));
            expectEquals (vc::formatEqValue (EqField::GainDb, 18.0f), juce::String ("+18.0 dB"));
            expectEquals (vc::formatEqValue (EqField::Q, 0.71f), juce::String ("0.71"));
            expectEquals (vc::formatEqValue (EqField::OutputGainDb, 2.0f), juce::String ("+2.0 dB"));
            expectEquals (vc::formatEqValue (EqField::OutputGainDb, 0.0f), juce::String ("0.0 dB"));
            expectEquals (vc::formatEqValue (EqField::OutputGainDb, -12.0f), juce::String ("-12.0 dB"));
            expectEquals (vc::formatEqValue (EqField::Q, 10.0f), juce::String ("10.00"));
            expectEquals (vc::formatEqValue (EqField::Q, 0.1f), juce::String ("0.10"));
        }

        beginTest ("EQ数値欄のホイール・矢印キーの刻み（周波数とQは×2^(1/12)、ゲインは0.5dB）");
        {
            expectEquals (vc::stepEqValue (EqField::Hz, 1000.0f, +1), 1059.0f);
            expectEquals (vc::stepEqValue (EqField::Hz, 1000.0f, -1), 944.0f);
            expectEquals (vc::stepEqValue (EqField::Hz, 20.0f, -1), 20.0f);       // 下端で止まる
            expectEquals (vc::stepEqValue (EqField::Hz, 20000.0f, +1), 20000.0f); // 上端で止まる
            expect (vc::stepEqValue (EqField::Hz, 20.0f, +1) > 20.0f, "下端から上へ動く");

            expectEquals (vc::stepEqValue (EqField::GainDb, 0.0f, +1), 0.5f);
            expectEquals (vc::stepEqValue (EqField::GainDb, 0.0f, -1), -0.5f);
            expectEquals (vc::stepEqValue (EqField::GainDb, 17.8f, +1), 18.0f);
            expectEquals (vc::stepEqValue (EqField::GainDb, -18.0f, -1), -18.0f);

            expectEquals (vc::stepEqValue (EqField::OutputGainDb, 2.0f, +1), 2.5f);
            expectEquals (vc::stepEqValue (EqField::OutputGainDb, 2.0f, -1), 1.5f);
            expectEquals (vc::stepEqValue (EqField::OutputGainDb, 11.8f, +1), 12.0f);  // 上端で止まる（±18ではなく±12）
            expectEquals (vc::stepEqValue (EqField::OutputGainDb, -12.0f, -1), -12.0f);

            expectEquals (vc::stepEqValue (EqField::Q, 0.71f, +1), 0.75f);
            expectEquals (vc::stepEqValue (EqField::Q, 0.71f, -1), 0.67f);
            expectEquals (vc::stepEqValue (EqField::Q, 0.1f, +1), 0.11f);         // 丸めて変わらない前に最小刻みで動く
            expectEquals (vc::stepEqValue (EqField::Q, 10.0f, +1), 10.0f);

            // どの位置から上下へ1回ずつ動いても、範囲内で単調に動く（丸めで止まったり逆行したりしない）。
            for (float hz = 20.0f; hz < 20000.0f; hz *= 1.37f)
                expect (vc::stepEqValue (EqField::Hz, hz, +1) > std::round (hz) - 0.5f, "hz=" + juce::String (hz));
        }
    }

    // docs/design.md 10.3節「EQプリセットボタン」「元に戻す」、D-026。値・導出規則・押したときの動作・取り消しの記録（UIから切り出した純粋関数）。
    void runEqPresetTests()
    {
        using vc::EqPresetId;
        using vc::EqState;
        using T = vc::EqType;

        // 仕様書（docs/spec.md）の値を、Params.hとは独立に書いた期待値。値を1つ変えると落ちる。
        const std::array<vc::EqBandSettings, vc::kEqBands> a2Bands { { { true, T::LowShelf, 26.0f, -18.0f, 0.48f },
                                                                       { true, T::Peak, 216.0f, 1.0f, 0.75f },
                                                                       { true, T::Peak, 450.0f, -2.5f, 1.0f },
                                                                       { true, T::Peak, 2500.0f, 4.0f, 0.70f },
                                                                       { true, T::HighShelf, 5741.0f, 2.0f, 1.0f } } };
        const std::array<vc::EqBandSettings, vc::kEqBands> a3Bands { { { true, T::LowShelf, 26.0f, -18.0f, 0.48f },
                                                                       { true, T::Peak, 216.0f, 0.0f, 0.75f },
                                                                       { true, T::Peak, 400.0f, -3.0f, 1.0f },
                                                                       { true, T::Peak, 3000.0f, 5.0f, 0.70f },
                                                                       { true, T::HighShelf, 5000.0f, 4.0f, 1.0f } } };

        const auto sameBands = [] (const std::array<vc::EqBandSettings, vc::kEqBands>& x, const std::array<vc::EqBandSettings, vc::kEqBands>& y)
        {
            for (size_t i = 0; i < x.size(); ++i)
                if (x[i].on != y[i].on || x[i].type != y[i].type || ! same (x[i].hz, y[i].hz) || ! same (x[i].gainDb, y[i].gainDb) || ! same (x[i].q, y[i].q))
                    return false;

            return true;
        };

        beginTest ("EQプリセット: A2・A3の値と名前・説明、kEqDefaultsはA2のバンド");
        {
            expect (sameBands (vc::kEqPresets[0].bands, a2Bands), "A2のバンド");
            expect (sameBands (vc::kEqPresets[1].bands, a3Bands), "A3のバンド");
            expect (sameBands (vc::kEqDefaults, a2Bands), "kEqDefaultsはA2");
            expectEquals (juce::String (vc::kEqPresets[0].name), juce::String ("A2"));
            expectEquals (juce::String (vc::kEqPresets[1].name), juce::String ("A3"));
            expect (juce::String::fromUTF8 (vc::kEqPresets[0].description).contains (juce::String::fromUTF8 ("自然なクリアさ")));
            expect (juce::String::fromUTF8 (vc::kEqPresets[1].description).contains (juce::String::fromUTF8 ("声の輪郭がはっきり")));
            expectEquals (juce::String::fromUTF8 (vc::kEqNoneName), juce::String::fromUTF8 ("EQなし"));
            expectEquals (juce::String::fromUTF8 (vc::kEqCustomName), juce::String::fromUTF8 ("カスタム"));
            expectEquals (vc::kEqOutputGainDefaultDb, vc::kEqPresets[0].outputGainDb, "出力ゲインの既定はA2の値（値を二重に持たない）");
        }

        beginTest ("EQプリセット: 値はsanitizeEqBandとroundEqValueで変わらない（変わる値だと永遠にカスタム表示になる）、A2とA3は違う、出力ゲインは0.1 dB刻みで範囲内");
        {
            for (const auto& preset : vc::kEqPresets)
            {
                for (size_t i = 0; i < preset.bands.size(); ++i)
                {
                    const auto& b = preset.bands[i];
                    const auto sanitized = vc::sanitizeEqBand (b, vc::kEqDefaults[i]);
                    expect (same (sanitized.hz, b.hz) && same (sanitized.gainDb, b.gainDb) && same (sanitized.q, b.q), juce::String (preset.name) + " band" + juce::String ((int) i + 1) + " sanitize");
                    expect (same (vc::roundEqValue (vc::EqField::Hz, b.hz), b.hz), juce::String (preset.name) + " hzの丸め");
                    expect (same (vc::roundEqValue (vc::EqField::GainDb, b.gainDb), b.gainDb), juce::String (preset.name) + " gainの丸め");
                    expect (same (vc::roundEqValue (vc::EqField::Q, b.q), b.q), juce::String (preset.name) + " Qの丸め");
                    expect (b.on, "5バンドとも有効");
                }

                expect (same (vc::roundEqValue (vc::EqField::OutputGainDb, preset.outputGainDb), preset.outputGainDb), juce::String (preset.name) + " 出力ゲインは0.1 dB刻みで範囲内");
            }

            expect (! sameBands (vc::kEqPresets[0].bands, vc::kEqPresets[1].bands), "A2とA3のバンドは違う");
        }

        beginTest ("EQプリセット: 出力ゲインの値（声量を下げない。D-026。+2 dB前後）");
        {
            for (const auto& preset : vc::kEqPresets)
                expect (preset.outputGainDb >= 1.0f && preset.outputGainDb <= 3.0f, juce::String (preset.name) + ": " + juce::String (preset.outputGainDb, 1) + " dB");
        }

        const auto stateOf = [] (bool on, const std::array<vc::EqBandSettings, vc::kEqBands>& bands, float gain)
        {
            EqState e;
            e.on = on;
            e.bands = bands;
            e.outputGainDb = gain;
            return e;
        };

        const float a2Gain = vc::kEqPresets[0].outputGainDb, a3Gain = vc::kEqPresets[1].outputGainDb;

        beginTest ("EQプリセット: 表示中のプリセットの導出（OFFはEQなし、ONで一致ならA2/A3、不一致はカスタム）");
        {
            expect (vc::deriveEqPreset (stateOf (false, a2Bands, a2Gain)) == EqPresetId::None, "OFFならA2の値でもEQなし");
            expect (vc::deriveEqPreset (stateOf (false, a3Bands, a3Gain)) == EqPresetId::None, "OFFならA3の値でもEQなし");
            expect (vc::deriveEqPreset (stateOf (false, vc::kEqDefaults, 0.0f)) == EqPresetId::None, "OFF・初期値はEQなし");
            expect (vc::deriveEqPreset (EqState()) == EqPresetId::None, "既定のEqStateはOFFでEQなし");
            expect (vc::deriveEqPreset (stateOf (true, a2Bands, a2Gain)) == EqPresetId::A2, "ONでA2と一致");
            expect (vc::deriveEqPreset (stateOf (true, a3Bands, a3Gain)) == EqPresetId::A3, "ONでA3と一致");

            // 出力ゲインも一致の条件（バンドがA2でも、ゲインが違えばカスタム）。
            expect (vc::deriveEqPreset (stateOf (true, a2Bands, a2Gain + 0.5f)) == EqPresetId::Custom, "出力ゲインが違えばカスタム");
            expect (vc::deriveEqPreset (stateOf (true, a2Bands, 0.0f)) == EqPresetId::Custom, "出力ゲインが0 dBならカスタム");

            // 初回にEQスイッチをONにしただけでA2になる（既定のバンドと出力ゲインがA2の値。D-026）。
            EqState firstRun;
            firstRun.on = true;
            expect (vc::deriveEqPreset (firstRun) == EqPresetId::A2, "既定の値でEQをONにするとA2");
            auto fromParams = vc::AtomicParams().loadEq();
            fromParams.on = true;
            expect (vc::deriveEqPreset (fromParams) == EqPresetId::A2, "AtomicParamsの既定でEQをONにするとA2");
            vc::SavedSettings fresh = vc::loadSettings (juce::PropertySet());
            EqState fromFile;
            fromFile.on = true;
            fromFile.bands = fresh.eqBands;
            fromFile.outputGainDb = fresh.eqOutputGainDb;
            expect (vc::deriveEqPreset (fromFile) == EqPresetId::A2, "キーのない設定ファイルでEQをONにするとA2");

            // 1つの値が違えばカスタム。
            for (size_t i = 0; i < a2Bands.size(); ++i)
            {
                auto b = a2Bands;
                b[i].hz += 1.0f;
                expect (vc::deriveEqPreset (stateOf (true, b, a2Gain)) == EqPresetId::Custom, "周波数が1 Hz違う band" + juce::String ((int) i + 1));
                b = a2Bands;
                b[i].gainDb += 0.1f;
                expect (vc::deriveEqPreset (stateOf (true, b, a2Gain)) == EqPresetId::Custom, "ゲインが0.1 dB違う band" + juce::String ((int) i + 1));
                b = a2Bands;
                b[i].q += 0.01f;
                expect (vc::deriveEqPreset (stateOf (true, b, a2Gain)) == EqPresetId::Custom, "Qが0.01違う band" + juce::String ((int) i + 1));
                b = a2Bands;
                b[i].on = false;
                expect (vc::deriveEqPreset (stateOf (true, b, a2Gain)) == EqPresetId::Custom, "無効にしたband" + juce::String ((int) i + 1));
                b = a2Bands;
                b[i].type = b[i].type == T::Peak ? T::HighCut : T::Peak;
                expect (vc::deriveEqPreset (stateOf (true, b, a2Gain)) == EqPresetId::Custom, "タイプが違うband" + juce::String ((int) i + 1));
            }

            // 表示の精度より小さい誤差（設定ファイルを経由した値のずれ）は一致のまま。
            auto near = a2Bands;
            near[1].hz += 0.3f;
            near[2].gainDb += 0.04f;
            near[3].q += 0.004f;
            expect (vc::deriveEqPreset (stateOf (true, near, a2Gain + 0.04f)) == EqPresetId::A2, "表示の精度より小さい誤差はA2のまま");
        }

        beginTest ("EQプリセット: 保存→読み込みを通しても同じプリセットと判定される");
        {
            for (size_t p = 0; p < vc::kEqPresets.size(); ++p)
            {
                vc::SavedSettings s;
                s.eqEnabled = true;
                s.eqBands = vc::kEqPresets[p].bands;
                s.eqOutputGainDb = vc::kEqPresets[p].outputGainDb;

                juce::PropertySet props;
                vc::storeMicSettings (props, s);
                const auto out = vc::loadSettings (props);
                EqState e;
                e.on = out.eqEnabled;
                e.bands = out.eqBands;
                e.outputGainDb = out.eqOutputGainDb;
                expect (vc::deriveEqPreset (e) == static_cast<EqPresetId> (p + 1), juce::String (vc::kEqPresets[p].name) + "の往復");
            }

            // 手編集で文字列になった値（小数の桁が違う）でも、表示の精度で一致すればプリセットのまま。
            juce::PropertySet props;
            vc::SavedSettings a2;
            a2.eqEnabled = true;
            a2.eqBands = vc::kEqPresets[0].bands;
            a2.eqOutputGainDb = vc::kEqPresets[0].outputGainDb;
            vc::storeMicSettings (props, a2);
            props.setValue (vc::eqBandKey (3, "Hz"), "2500.2");
            EqState e;
            e.on = true;
            e.bands = vc::loadSettings (props).eqBands;
            e.outputGainDb = a2Gain;
            expect (vc::deriveEqPreset (e) == EqPresetId::A2, "2500.2 HzはA2のまま");
        }

        beginTest ("EQプリセット: メインのマイク処理ボタンの文言（EQ OFF / EQ A2 / EQ A3 / EQ カスタム）");
        {
            expectEquals (vc::eqStatusText (EqPresetId::None), juce::String ("EQ OFF"));
            expectEquals (vc::eqStatusText (EqPresetId::A2), juce::String ("EQ A2"));
            expectEquals (vc::eqStatusText (EqPresetId::A3), juce::String ("EQ A3"));
            expectEquals (vc::eqStatusText (EqPresetId::Custom), juce::String ("EQ ") + juce::String::fromUTF8 ("カスタム"));
        }

        beginTest ("EQプリセット: 押した結果（EQなしはOFFにするだけ、A2・A3は5バンドと出力ゲインを書き換えてON、すでに同じ表示なら何もしない）");
        {
            // EQなし: OFFにするだけ。バンドの値と出力ゲインは変えない。
            auto custom = stateOf (true, a3Bands, 5.5f);
            const auto none = vc::eqStateAfterPreset (EqPresetId::None, custom);
            expect (none.has_value() && ! none->on, "EQなしでOFFになる");
            expect (none.has_value() && sameBands (none->bands, a3Bands) && same (none->outputGainDb, 5.5f), "EQなしは値を変えない");
            expect (! vc::eqStateAfterPreset (EqPresetId::None, stateOf (false, a2Bands, a2Gain)).has_value(), "すでにOFFなら何もしない");

            // A2: 書き換えてON。
            const auto a2 = vc::eqStateAfterPreset (EqPresetId::A2, stateOf (false, a3Bands, 0.0f));
            expect (a2.has_value() && a2->on && sameBands (a2->bands, a2Bands) && same (a2->outputGainDb, a2Gain), "A2に書き換えてON");
            const auto a3 = vc::eqStateAfterPreset (EqPresetId::A3, stateOf (true, a2Bands, a2Gain));
            expect (a3.has_value() && a3->on && sameBands (a3->bands, a3Bands) && same (a3->outputGainDb, a3Gain), "A3に書き換えてON");
            expect (! vc::eqStateAfterPreset (EqPresetId::A2, stateOf (true, a2Bands, a2Gain)).has_value(), "ONでA2と一致していれば何もしない");

            // OFFでA2の値のとき、A2を押すとONにするだけ（値は同じ）。
            const auto turnOn = vc::eqStateAfterPreset (EqPresetId::A2, stateOf (false, a2Bands, a2Gain));
            expect (turnOn.has_value() && turnOn->on, "OFFでA2の値のときA2を押すとON");

            // 出力ゲインだけ違う（カスタム）ときにA2を押すと、出力ゲインが書き換わる。
            const auto fixGain = vc::eqStateAfterPreset (EqPresetId::A2, stateOf (true, a2Bands, 7.0f));
            expect (fixGain.has_value() && same (fixGain->outputGainDb, a2Gain), "出力ゲインもA2の値になる");
            expect (! vc::eqStateAfterPreset (EqPresetId::Custom, custom).has_value(), "カスタムは押せない");
        }

        beginTest ("EQプリセット: 「元に戻す」は選び始める前の状態へ戻す（続けて押しても記録は最初のまま、変化なしは記録しない、clearで無効）");
        {
            vc::EqPresetUndo undo;
            expect (! undo.isAvailable(), "最初は無効");
            expect (! undo.undo().has_value(), "無効のときundoは何も返さない");

            const auto original = stateOf (true, a3Bands, 5.5f); // カスタム（手で合わせた値）

            // 変化なしの押下は記録しない。
            expect (! undo.press (EqPresetId::Custom, original).has_value() && ! undo.isAvailable(), "カスタムは押せず記録もしない");
            expect (! undo.press (EqPresetId::None, stateOf (false, a2Bands, a2Gain)).has_value() && ! undo.isAvailable(), "すでにOFFのEQなしは記録しない");

            // カスタム → A2 → A3 → EQなし と試しても、戻り先は最初のカスタム。
            auto current = original;
            for (const auto id : { EqPresetId::A2, EqPresetId::A3, EqPresetId::None })
            {
                const auto next = undo.press (id, current);
                expect (next.has_value(), "状態が変わる");

                if (next.has_value())
                    current = *next;

                expect (undo.isAvailable(), "押した後は有効");
            }

            expect (! current.on, "最後はEQなし（OFF）");

            const auto restored = undo.undo();
            expect (restored.has_value() && restored->on == original.on && sameBands (restored->bands, original.bands)
                        && same (restored->outputGainDb, original.outputGainDb), "最初のカスタムへ戻る（5バンド・出力ゲイン・ON/OFF）");
            expect (! undo.isAvailable(), "戻したら無効");
            expect (! undo.undo().has_value(), "2回目は何も返さない");

            // clear（バンドの値・出力ゲインを変えたとき、ウィンドウを非表示にしたとき）で無効。
            expect (undo.press (EqPresetId::A2, original).has_value() && undo.isAvailable(), "再び記録");
            undo.clear();
            expect (! undo.isAvailable() && ! undo.undo().has_value(), "clearで無効");

            // clear後に押すと、その時点の状態を新しく記録する。
            const auto second = stateOf (false, a2Bands, 0.0f);
            expect (undo.press (EqPresetId::A3, second).has_value(), "clear後の押下");
            const auto back = undo.undo();
            expect (back.has_value() && ! back->on && same (back->outputGainDb, 0.0f), "clear後は新しい記録へ戻る");
        }
    }

    void runPresetFromIdTests()
    {
        beginTest ("presetFromId: 既知のidは対応するPresetを返す");
        {
            expect (vc::presetFromId ("normal") == vc::Preset::Normal);
            expect (vc::presetFromId ("echo") == vc::Preset::Echo);
            expect (vc::presetFromId ("helium") == vc::Preset::Helium);
            expect (vc::presetFromId ("minion") == vc::Preset::Minion);
            expect (vc::presetFromId ("giant") == vc::Preset::Giant);
            expect (vc::presetFromId ("kerokero") == vc::Preset::Kerokero);
            expect (vc::presetFromId ("robot") == vc::Preset::Robot);
            expect (vc::presetFromId ("talkbox") == vc::Preset::Talkbox);
        }

        beginTest ("presetFromId: 大文字小文字は区別しない");
        {
            expect (vc::presetFromId ("ECHO") == vc::Preset::Echo);
            expect (vc::presetFromId ("Talkbox") == vc::Preset::Talkbox);
        }

        beginTest ("presetFromId: 不明なプリセット名はNormalになる");
        {
            expect (vc::presetFromId ("unknown-preset") == vc::Preset::Normal);
            expect (vc::presetFromId ({}) == vc::Preset::Normal);
        }
    }

    // docs/plan.md 3章T-007「ConnectionMonitor: カウンタが2.0秒止まる→CloseAndFail、1.9秒→None。
    // 異常状態でTryReopenがt=+2,+4,+6秒。一覧変更通知あり・デバイスあり→即TryReopen。
    // エラーフラグ→即CloseAndFail。再オープン要求→即CloseAndFailの後TryReopen。」
    void runConnectionMonitorTests()
    {
        using Action = vc::ConnectionMonitor::Action;

        beginTest ("ConnectionMonitor: カウンタが2.0秒止まるとCloseAndFail、1.9秒ではNone");
        {
            vc::ConnectionMonitor mon;
            // 初回呼び出しは基準を記録するだけ(比較対象がまだない)。
            expect (mon.update (0, 0, 0, false, false, true, false) == Action::None);
            expect (! mon.isFailed());

            expect (mon.update (1900, 0, 0, false, false, true, false) == Action::None);
            expect (! mon.isFailed());

            expect (mon.update (2000, 0, 0, false, false, true, false) == Action::CloseAndFail);
            expect (mon.isFailed());
        }

        // 片方だけ止まる異常(JUCE 9のWASAPI入力スレッドは1秒タイムアウトで通知なしに終了する)は、
        // もう一方が進み続けていても検出する。fixedIn=trueなら入力を固定・出力を進める。逆も同様。
        for (const bool fixedIn : { true, false })
        {
            const juce::String which = juce::String::fromUTF8 (fixedIn ? "入力が止まり出力は進行" : "出力が止まり入力は進行");

            beginTest ("ConnectionMonitor: " + which + juce::String::fromUTF8 (" → 2.0秒でCloseAndFail、1.9秒ではNone"));
            {
                auto run = [&] (juce::int64 stallMs)
                {
                    vc::ConnectionMonitor mon;
                    mon.update (0, 0, 0, false, false, true, false);

                    juce::uint64 moving = 0;
                    for (juce::int64 t = 100; t < stallMs; t += 100)
                    {
                        ++moving;
                        expect (mon.update (t, fixedIn ? 0 : moving, fixedIn ? moving : 0, false, false, true, false) == Action::None);
                    }

                    ++moving;
                    return mon.update (stallMs, fixedIn ? 0 : moving, fixedIn ? moving : 0, false, false, true, false);
                };

                expect (run (1900) == Action::None);
                expect (run (2000) == Action::CloseAndFail);
            }
        }

        beginTest ("ConnectionMonitor: カウンタが進み続けていれば異常にならない");
        {
            vc::ConnectionMonitor mon;
            expect (mon.update (0, 0, 0, false, false, true, false) == Action::None);

            juce::uint64 in = 0, out = 0;
            for (juce::int64 t = 100; t <= 5000; t += 100)
            {
                ++in; ++out;
                expect (mon.update (t, in, out, false, false, true, false) == Action::None);
            }

            expect (! mon.isFailed());
        }

        beginTest ("ConnectionMonitor: 異常状態でのTryReopenはt=+2,+4,+6秒(2秒ごと)");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false); // 初回
            expect (mon.update (2000, 0, 0, false, false, true, false) == Action::CloseAndFail); // 起点t0=2000

            expect (mon.update (3000, 0, 0, false, false, false, false) == Action::None); // +1秒: まだ
            expect (mon.update (4000, 0, 0, false, false, false, false) == Action::TryReopen); // +2秒
            expect (mon.update (5000, 0, 0, false, false, false, false) == Action::None);
            expect (mon.update (6000, 0, 0, false, false, false, false) == Action::TryReopen); // +4秒
            expect (mon.update (7000, 0, 0, false, false, false, false) == Action::None);
            expect (mon.update (8000, 0, 0, false, false, false, false) == Action::TryReopen); // +6秒
        }

        beginTest ("ConnectionMonitor: 一覧変更通知あり・デバイスありなら即TryReopen");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            mon.update (2000, 0, 0, false, false, true, false); // CloseAndFail(次回予定はt=4000)

            // まだ2秒経っていない(t=2100)が、一覧変更通知でデバイスが戻っていれば即TryReopen。
            expect (mon.update (2100, 0, 0, false, false, true, true) == Action::TryReopen);
        }

        beginTest ("ConnectionMonitor: 一覧変更通知があってもデバイスが無ければ異常状態でもTryReopenしない");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            mon.update (2000, 0, 0, false, false, true, false); // CloseAndFail(次回予定はt=4000)

            expect (mon.update (2100, 0, 0, false, false, false, true) == Action::None);
            expect (mon.update (3900, 0, 0, false, false, false, true) == Action::None);
            expect (mon.update (4000, 0, 0, false, false, false, false) == Action::TryReopen); // 通常のスケジュールは有効
        }

        beginTest ("ConnectionMonitor: 一覧変更による再試行の次の再試行はそこから+2秒");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            mon.update (2000, 0, 0, false, false, true, false); // CloseAndFail
            expect (mon.update (2100, 0, 0, false, false, true, true) == Action::TryReopen); // 一覧変更で即時

            expect (mon.update (4000, 0, 0, false, false, false, false) == Action::None); // 元の予定(4000)ではない
            expect (mon.update (4099, 0, 0, false, false, false, false) == Action::None);
            expect (mon.update (4100, 0, 0, false, false, false, false) == Action::TryReopen); // 2100+2000
            expect (mon.update (6100, 0, 0, false, false, false, false) == Action::TryReopen); // さらに+2秒
        }

        beginTest ("ConnectionMonitor: 健常時の一覧変更通知は、デバイスがあれば無視する");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);

            juce::uint64 in = 0, out = 0;
            for (juce::int64 t = 100; t <= 1000; t += 100)
            {
                ++in; ++out;
                expect (mon.update (t, in, out, false, false, true, true) == Action::None);
            }

            expect (! mon.isFailed());
        }

        beginTest ("ConnectionMonitor: 健常時に一覧変更があり使用中デバイスが一覧に無ければ即CloseAndFail");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            expect (mon.update (100, 1, 1, false, false, false, false) == Action::None); // 通知なしなら一覧だけでは判定しない
            expect (mon.update (200, 2, 2, false, false, false, true) == Action::CloseAndFail);
            expect (mon.isFailed());
            expect (mon.update (2200, 2, 2, false, false, false, false) == Action::TryReopen); // 以後は+2秒ごと
        }

        beginTest ("ConnectionMonitor: 異常状態中のエラーフラグ・再オープン要求はCloseAndFailを重ねて返さない");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            expect (mon.update (100, 0, 0, true, false, true, false) == Action::CloseAndFail);

            expect (mon.update (200, 0, 0, true, true, false, false) == Action::None);
            expect (mon.update (2100, 0, 0, true, false, false, false) == Action::TryReopen);
        }

        beginTest ("ConnectionMonitor: enterFailed(開くこと自体に失敗)後は2秒ごとにTryReopen");
        {
            vc::ConnectionMonitor mon;
            mon.enterFailed (1000);
            expect (mon.isFailed());

            expect (mon.update (2900, 0, 0, false, false, false, false) == Action::None);
            expect (mon.update (3000, 0, 0, false, false, false, false) == Action::TryReopen);
            expect (mon.update (4900, 0, 0, false, false, false, false) == Action::None);
            expect (mon.update (5000, 0, 0, false, false, false, false) == Action::TryReopen);
        }

        beginTest ("ConnectionMonitor: エラーフラグは即CloseAndFail");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            expect (mon.update (100, 0, 0, true, false, true, false) == Action::CloseAndFail);
            expect (mon.isFailed());
        }

        beginTest ("ConnectionMonitor: 再オープン要求は即CloseAndFail。その後はスケジュールどおりTryReopen");
        {
            vc::ConnectionMonitor mon;
            mon.update (0, 0, 0, false, false, true, false);
            expect (mon.update (100, 0, 0, false, true, true, false) == Action::CloseAndFail);
            expect (mon.isFailed());

            expect (mon.update (2000, 0, 0, false, false, false, false) == Action::None);     // 100+2000=2100未満
            expect (mon.update (2100, 0, 0, false, false, false, false) == Action::TryReopen);
        }
    }

    // docs/plan.md 3章T-007「StatsLog: 整形した行が全項目...を含む。1MB超の一時ファイル→
    // 作り直し後のサイズ0。1MB以下→変化なし。」
    void runStatsLogTests()
    {
        beginTest ("StatsLog: formatStatsLineが全項目(経過時間・レイテンシ・充填量・アンダーラン/オーバーラン・速度比補正・CPU・メモリ)を含む");
        {
            vc::StatsSnapshot s;
            s.elapsedSeconds = 3661.0;
            s.latencyMs = 45.2;
            s.fillMs = 12.3;
            s.underruns = 3;
            s.overruns = 1;
            s.speedCorrectionPpm = -15.5;
            s.cpuPercent = 0.8;
            s.memoryBytes = (std::int64_t) 42 * 1024 * 1024;

            const auto line = vc::formatStatsLine (s);

            // 値だけでなくラベルとの対応も検証する(値が別の項目に入れ替わる不具合を検出する)。
            expect (line.contains ("t=3661s"));          // 経過時間
            expect (line.contains ("latencyMs=45.2"));   // レイテンシ
            expect (line.contains ("fillMs=12.3"));      // 充填量
            expect (line.contains ("underruns=3"));
            expect (line.contains ("overruns=1"));
            expect (line.contains ("speedPpm=-15.5"));   // 速度比補正
            expect (line.contains ("cpu=0.8%"));         // CPU使用率
            expect (line.contains ("memMB=42.0"));       // メモリ(MB)
            expect (line.contains ("nr=OFF"));           // ノイズ除去（既定はOFF）
            expect (line.contains ("eq=OFF"));           // EQ
        }

        beginTest ("StatsLog: ノイズ除去とEQのON/OFFが行に出る（CPU要件の判定条件を区別するため）");
        {
            vc::StatsSnapshot s;
            s.nrEnabled = true;
            s.eqEnabled = false;
            auto line = vc::formatStatsLine (s);
            expect (line.contains ("nr=ON") && line.contains ("eq=OFF"), line);

            s.nrEnabled = false;
            s.eqEnabled = true;
            line = vc::formatStatsLine (s);
            expect (line.contains ("nr=OFF") && line.contains ("eq=ON"), line);

            s.nrEnabled = true;
            line = vc::formatStatsLine (s);
            expect (line.contains ("nr=ON") && line.contains ("eq=ON"), line);
        }

        beginTest ("StatsLog: 速度比補正が正のときは符号を付ける");
        {
            vc::StatsSnapshot s;
            s.speedCorrectionPpm = 12.0;
            expect (vc::formatStatsLine (s).contains ("speedPpm=+12.0"));
        }

        beginTest ("StatsLog: resetIfLarger 1MB超の一時ファイルは作り直し後にサイズ0");
        {
            juce::File tmp = juce::File::createTempFile ("statslog_big");
            const juce::String big = juce::String::repeatedString ("0123456789", 110000); // 約1.1MB
            tmp.replaceWithText (big);
            expect (tmp.getSize() > 1024 * 1024);

            vc::resetIfLarger (tmp, 1024 * 1024);
            expect (tmp.getSize() == 0);

            tmp.deleteFile();
        }

        beginTest ("StatsLog: resetIfLarger 1MB以下は変化なし");
        {
            juce::File tmp = juce::File::createTempFile ("statslog_small");
            const juce::String content = "hello";
            tmp.replaceWithText (content);

            vc::resetIfLarger (tmp, 1024 * 1024);

            expect (tmp.existsAsFile());
            expect (tmp.loadFileAsString() == content);

            tmp.deleteFile();
        }
    }
};

static AppLogicTests appLogicTests;

} // namespace
