#include "RecordingTool.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include "core/Engine.h"
#include "core/PitchDetector.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <memory>
#include <numeric>

// ===== SECTION: RecordingTool実装（T-014） =====
// 検索用アンカー: WAV入出力 / 区間 / 位置合わせ / 指標 / 処理 / レポート / コマンド

namespace vc::rectool
{

namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr double kMinDb = -200.0;
constexpr double kFrameSec = 0.01;   // 指標・区間判定のフレーム（10ms）
constexpr int kSpectrumFft = 8192;    // 1/3オクターブの分析窓（48kHzで5.9Hz刻み、170ms）
constexpr double kAlignConfidence = 0.3;

double toDb (double meanSquare) noexcept
{
    return meanSquare > 1.0e-20 ? 10.0 * std::log10 (meanSquare) : kMinDb;
}

double peakToDb (double peak) noexcept
{
    return peak > 1.0e-10 ? 20.0 * std::log10 (peak) : kMinDb;
}

int frameLength (double fs) noexcept
{
    return std::max (1, (int) std::lround (fs * kFrameSec));
}

// 逐次のradix-2 FFT（in-place）。相互相関とスペクトルの分析用（サイズは2の累乗）。
void fftInPlace (std::vector<std::complex<double>>& a, bool inverse)
{
    const size_t n = a.size();

    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;

        for (; (j & bit) != 0; bit >>= 1)
            j ^= bit;

        j ^= bit;

        if (i < j)
            std::swap (a[i], a[j]);
    }

    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double angle = (inverse ? 2.0 : -2.0) * kPi / (double) len;
        const std::complex<double> wl (std::cos (angle), std::sin (angle));

        for (size_t i = 0; i < n; i += len)
        {
            std::complex<double> w (1.0, 0.0);

            for (size_t k = 0; k < len / 2; ++k)
            {
                const auto u = a[i + k];
                const auto v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }

    if (inverse)
        for (auto& v : a)
            v /= (double) n;
}

// 範囲 [a, b) のサンプル範囲（この音声の長さに収める）。空ならfalse。
bool sampleRange (const Segment& s, double fs, size_t total, size_t& a, size_t& b) noexcept
{
    const double lo = std::max (0.0, std::round (s.startSec * fs));
    const double hi = std::min ((double) total, std::round (s.endSec * fs));

    if (hi <= lo)
        return false;

    a = (size_t) lo;
    b = (size_t) hi;
    return true;
}
} // namespace

// ===== SECTION: WAV入出力 =====

bool readWav (const juce::File& file, Audio& out, juce::String& error)
{
    if (! file.existsAsFile())
    {
        error = "file not found: " + file.getFullPathName();
        return false;
    }

    auto stream = file.createInputStream();

    if (stream == nullptr)
    {
        error = "cannot open file: " + file.getFullPathName();
        return false;
    }

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatReader> reader (wav.createReaderFor (stream.release(), true));

    if (reader == nullptr || reader->lengthInSamples <= 0 || reader->sampleRate <= 0.0)
    {
        error = "cannot read as WAV: " + file.getFullPathName();
        return false;
    }

    const auto length = (int) reader->lengthInSamples;
    const int channels = (int) reader->numChannels;
    juce::AudioBuffer<float> buffer (channels, length);

    if (! reader->read (&buffer, 0, length, 0, true, true))
    {
        error = "read failed: " + file.getFullPathName();
        return false;
    }

    out.sampleRate = reader->sampleRate;
    out.numChannels = channels;
    out.samples.assign (buffer.getReadPointer (0), buffer.getReadPointer (0) + length);
    return true;
}

bool writeWav (const juce::File& file, const std::vector<float>& samples, double sampleRate, bool floatFormat, juce::String& error)
{
    auto stream = file.createOutputStream();

    if (stream == nullptr)
    {
        error = "cannot open for writing: " + file.getFullPathName();
        return false;
    }

    // createOutputStreamは既存ファイルの末尾に追記するため、先頭へ戻して切り詰める。
    if (auto* fos = dynamic_cast<juce::FileOutputStream*> (stream.get()))
    {
        fos->setPosition (0);
        fos->truncate();
    }

    std::unique_ptr<juce::OutputStream> os (std::move (stream));
    juce::WavAudioFormat wav;
    auto writer = wav.createWriterFor (os, juce::AudioFormatWriterOptions {}
                                         .withSampleRate (sampleRate)
                                         .withNumChannels (1)
                                         .withBitsPerSample (floatFormat ? 32 : 16)
                                         .withSampleFormat (floatFormat ? juce::AudioFormatWriterOptions::SampleFormat::floatingPoint
                                                                        : juce::AudioFormatWriterOptions::SampleFormat::integral));

    if (writer == nullptr)
    {
        error = "cannot create WAV writer: " + file.getFullPathName();
        return false;
    }

    const float* channel = samples.data();

    if (! writer->writeFromFloatArrays (&channel, 1, (int) samples.size()))
    {
        error = "write failed: " + file.getFullPathName();
        return false;
    }

    return true; // writerのデストラクタでヘッダーが確定する
}

// ===== SECTION: 区間 =====

const char* segKindId (SegKind kind) noexcept
{
    switch (kind)
    {
        case SegKind::Silence:      return "silence";
        case SegKind::Speech:       return "speech";
        case SegKind::Impact:       return "impact";
        case SegKind::SpeechImpact: return "speech+impact";
    }

    return "silence";
}

bool parseSegments (const juce::String& text, std::vector<Segment>& out, juce::String& error)
{
    out.clear();
    int lineNo = 0;

    for (auto line : juce::StringArray::fromLines (text))
    {
        ++lineNo;
        const auto hash = line.indexOfChar ('#');

        if (hash >= 0)
            line = line.substring (0, hash);

        line = line.trim();

        if (line.isEmpty())
            continue;

        juce::StringArray tokens;
        tokens.addTokens (line, " \t,", "");
        tokens.removeEmptyStrings();

        if (tokens.size() != 3)
        {
            error = "segments line " + juce::String (lineNo) + ": expected \"<start sec> <end sec> <kind>\"";
            return false;
        }

        Segment s;
        s.startSec = tokens[0].getDoubleValue();
        s.endSec = tokens[1].getDoubleValue();
        bool known = false;

        for (auto kind : { SegKind::Silence, SegKind::Speech, SegKind::Impact, SegKind::SpeechImpact })
            if (tokens[2].equalsIgnoreCase (segKindId (kind)))
            {
                s.kind = kind;
                known = true;
            }

        if (! known)
        {
            error = "segments line " + juce::String (lineNo) + ": unknown kind \"" + tokens[2] + "\" (silence, speech, impact, speech+impact)";
            return false;
        }

        if (! (s.startSec >= 0.0 && s.endSec > s.startSec))
        {
            error = "segments line " + juce::String (lineNo) + ": need 0 <= start < end";
            return false;
        }

        out.push_back (s);
    }

    if (out.empty())
    {
        error = "segments file has no segments";
        return false;
    }

    return true;
}

namespace
{
// 10msフレームのdBFS（RMS）。
std::vector<double> frameLevelsDb (const std::vector<float>& x, double fs)
{
    const int h = frameLength (fs);
    const size_t n = x.size() / (size_t) h;
    std::vector<double> d (n);

    for (size_t i = 0; i < n; ++i)
    {
        double sum = 0.0;

        for (int k = 0; k < h; ++k)
        {
            const double v = x[i * (size_t) h + (size_t) k];
            sum += v * v;
        }

        d[i] = toDb (sum / h);
    }

    return d;
}

double percentile (std::vector<double> v, double p)
{
    if (v.empty())
        return kMinDb;

    std::sort (v.begin(), v.end());
    return v[(size_t) std::floor (p * (double) (v.size() - 1))];
}
} // namespace

std::vector<Segment> detectSegments (const std::vector<float>& x, double fs)
{
    const auto d = frameLevelsDb (x, fs);
    const int n = (int) d.size();
    std::vector<Segment> segs;

    if (n == 0)
        return segs;

    const double frameSec = (double) frameLength (fs) / fs;
    const double floorDb = std::max (percentile (d, 0.2), -75.0);
    std::vector<char> nonSilent ((size_t) n, 0);

    // 発話フレームの群（隙間200ms未満を結合）。120ms以上なら発話、未満なら打鍵。
    int groupStart = -1, groupEnd = -1;

    auto flush = [&]
    {
        if (groupStart < 0)
            return;

        const bool speech = groupEnd - groupStart + 1 >= 12;
        const int s = speech ? groupStart : std::max (groupStart - 1, 0);
        const int e = speech ? groupEnd + 1 : std::min (groupEnd + 3, n);
        segs.push_back ({ s * frameSec, e * frameSec, speech ? SegKind::Speech : SegKind::Impact });

        for (int i = std::max (s - 10, 0); i < std::min (e + 10, n); ++i)
            nonSilent[(size_t) i] = 1;

        groupStart = -1;
    };

    for (int i = 0; i < n; ++i)
    {
        if (d[(size_t) i] < floorDb + 20.0)
            continue;

        if (groupStart >= 0 && i - groupEnd > 20)
            flush();

        if (groupStart < 0)
            groupStart = i;

        groupEnd = i;
    }

    flush();

    // 無音: F + 10dB以下で、発話・打鍵から100ms以上離れ、300ms以上続く区間（3フレーム以下の隙間は埋める）。
    std::vector<char> candidate ((size_t) n, 0);

    for (int i = 0; i < n; ++i)
        candidate[(size_t) i] = d[(size_t) i] <= floorDb + 10.0 && ! nonSilent[(size_t) i];

    for (int i = 0; i < n;)
    {
        if (candidate[(size_t) i])
        {
            ++i;
            continue;
        }

        int j = i;

        while (j + 1 < n && ! candidate[(size_t) (j + 1)])
            ++j;

        if (i > 0 && j + 1 < n && j - i + 1 <= 3 && ! std::any_of (nonSilent.begin() + i, nonSilent.begin() + j + 1, [] (char c) { return c != 0; }))
            std::fill (candidate.begin() + i, candidate.begin() + j + 1, 1);

        i = j + 1;
    }

    for (int i = 0; i < n;)
    {
        if (! candidate[(size_t) i])
        {
            ++i;
            continue;
        }

        int j = i;

        while (j + 1 < n && candidate[(size_t) (j + 1)])
            ++j;

        if (j - i + 1 >= 30)
            segs.push_back ({ i * frameSec, (j + 1) * frameSec, SegKind::Silence });

        i = j + 1;
    }

    std::sort (segs.begin(), segs.end(), [] (const Segment& a, const Segment& b) { return a.startSec < b.startSec; });
    return segs;
}

// ===== SECTION: 位置合わせ =====

Alignment measureAlignment (const std::vector<float>& ref, const std::vector<float>& test, double fs, double maxLagSec)
{
    Alignment result;

    if (ref.size() < 64 || test.size() < 64)
        return result;

    // 粗い探索: 4サンプルの平均で間引いてFFTで相互相関を取る。細かい探索: 元のレートで±4サンプル。
    constexpr size_t kDecim = 4;
    auto decimate = [] (const std::vector<float>& v)
    {
        std::vector<double> out (v.size() / kDecim);

        for (size_t i = 0; i < out.size(); ++i)
        {
            double s = 0.0;

            for (size_t k = 0; k < kDecim; ++k)
                s += v[i * kDecim + k];

            out[i] = s / (double) kDecim;
        }

        return out;
    };

    const auto a = decimate (ref);
    const auto b = decimate (test);
    size_t size = 1;

    while (size < a.size() + b.size())
        size <<= 1;

    std::vector<std::complex<double>> fa (size), fb (size);

    for (size_t i = 0; i < a.size(); ++i)
        fa[i] = a[i];

    for (size_t i = 0; i < b.size(); ++i)
        fb[i] = b[i];

    fftInPlace (fa, false);
    fftInPlace (fb, false);

    for (size_t i = 0; i < size; ++i)
        fa[i] = std::conj (fa[i]) * fb[i]; // c[m] = sum_n a[n] b[n + m]

    fftInPlace (fa, true);

    const long maxLag = (long) std::floor (maxLagSec * fs / (double) kDecim);
    long bestLag = 0;
    double best = -1.0e300;

    for (long m = -maxLag; m <= maxLag; ++m)
    {
        const size_t index = (size_t) ((m + (long) size) % (long) size);

        if (fa[index].real() > best)
        {
            best = fa[index].real();
            bestLag = m;
        }
    }

    // 元のレートで精密化し、正規化する。
    auto correlationAt = [&] (long lag)
    {
        double sum = 0.0;

        for (size_t n = 0; n < ref.size(); ++n)
        {
            const long m = (long) n + lag;

            if (m >= 0 && m < (long) test.size())
                sum += (double) ref[n] * test[(size_t) m];
        }

        return sum;
    };

    long fineLag = bestLag * (long) kDecim;
    double fineBest = -1.0e300;

    for (long lag = bestLag * (long) kDecim - 4; lag <= bestLag * (long) kDecim + 4; ++lag)
    {
        const double c = correlationAt (lag);

        if (c > fineBest)
        {
            fineBest = c;
            fineLag = lag;
        }
    }

    double energyRef = 0.0, energyTest = 0.0;

    for (auto v : ref)
        energyRef += (double) v * v;

    for (auto v : test)
        energyTest += (double) v * v;

    result.lagSamples = (int) fineLag;
    result.correlation = energyRef > 0.0 && energyTest > 0.0 ? std::max (0.0, fineBest / std::sqrt (energyRef * energyTest)) : 0.0;
    result.confident = result.correlation >= kAlignConfidence;
    return result;
}

namespace
{
// BS.1770のK特性を通した信号（double）。プレフィルタ（高域シェルフ）→RLB（高域通過）の2つのバイクワッド。
std::vector<double> kWeight (const std::vector<float>& x, double fs)
{
    const double f0a = 1681.974450955533, Ga = 3.999843853973347, Qa = 0.7071752369554196;
    const double ka = std::tan (kPi * f0a / fs), vh = std::pow (10.0, Ga / 20.0), vb = std::pow (vh, 0.4996667741545416);
    const double a0a = 1.0 + ka / Qa + ka * ka;
    const double b1[3] = { (vh + vb * ka / Qa + ka * ka) / a0a, 2.0 * (ka * ka - vh) / a0a, (vh - vb * ka / Qa + ka * ka) / a0a };
    const double a1[2] = { 2.0 * (ka * ka - 1.0) / a0a, (1.0 - ka / Qa + ka * ka) / a0a };

    const double f0b = 38.13547087602444, Qb = 0.5003270373238773;
    const double kb = std::tan (kPi * f0b / fs);
    const double a0b = 1.0 + kb / Qb + kb * kb;
    const double a2[2] = { 2.0 * (kb * kb - 1.0) / a0b, (1.0 - kb / Qb + kb * kb) / a0b };

    std::vector<double> y (x.size());
    double s1a = 0.0, s2a = 0.0, s1b = 0.0, s2b = 0.0; // 転置直接形II
    const double b2[3] = { 1.0, -2.0, 1.0 };

    for (size_t i = 0; i < x.size(); ++i)
    {
        const double in = x[i];
        const double v = b1[0] * in + s1a;
        s1a = b1[1] * in - a1[0] * v + s2a;
        s2a = b1[2] * in - a1[1] * v;

        const double w = b2[0] * v + s1b;
        s1b = b2[1] * v - a2[0] * w + s2b;
        s2b = b2[2] * v - a2[1] * w;
        y[i] = w;
    }

    return y;
}
} // namespace

double kWeightedLevelDb (const std::vector<float>& x, double fs)
{
    const auto y = kWeight (x, fs);
    double sum = 0.0;

    for (auto v : y)
        sum += v * v;

    return y.empty() ? kMinDb : toDb (sum / (double) y.size());
}

// ===== SECTION: 指標 =====

namespace
{
// 範囲群の長時間平均パワースペクトルを1/3オクターブごとに積分した値 [dBFS]（正弦波の振幅Aが A^2/2 のパワー。RMSのdBFSと同じ基準）。
// Hann窓・50%重なり。窓（kSpectrumFft）より短い範囲は使わない。1フレームもなければfalse。
bool bandLevels (const std::vector<float>& x, double fs, const std::vector<std::pair<size_t, size_t>>& ranges, BandDb& out)
{
    const size_t n = (size_t) kSpectrumFft;
    std::vector<double> window (n);
    double windowPower = 0.0;

    for (size_t i = 0; i < n; ++i)
    {
        window[i] = 0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) n);
        windowPower += window[i] * window[i];
    }

    std::vector<double> psd (n / 2 + 1, 0.0);
    std::vector<std::complex<double>> buf (n);
    int frames = 0;

    for (const auto& r : ranges)
        for (size_t pos = r.first; pos + n <= r.second; pos += n / 2)
        {
            for (size_t i = 0; i < n; ++i)
                buf[i] = (double) x[pos + i] * window[i];

            fftInPlace (buf, false);

            for (size_t k = 0; k <= n / 2; ++k)
            {
                const double scale = (k == 0 || k == n / 2) ? 1.0 : 2.0; // 片側
                psd[k] += scale * std::norm (buf[k]) / (fs * windowPower);
            }

            ++frames;
        }

    if (frames == 0)
    {
        out.fill (kMinDb);
        return false;
    }

    const double df = fs / (double) n;

    for (int b = 0; b < kNumBands; ++b)
    {
        const double centre = 1000.0 * std::pow (2.0, (double) (b - 12) / 3.0);
        const double lo = centre / std::pow (2.0, 1.0 / 6.0);
        const double hi = centre * std::pow (2.0, 1.0 / 6.0);
        double power = 0.0;

        for (size_t k = 0; k <= n / 2; ++k)
        {
            const double binLo = ((double) k - 0.5) * df, binHi = ((double) k + 0.5) * df;
            const double overlap = std::min (binHi, hi) - std::max (binLo, lo);

            if (overlap > 0.0)
                power += psd[k] / (double) frames * overlap;
        }

        out[(size_t) b] = toDb (power);
    }

    return true;
}

FileStats measureFile (const juce::String& name, const std::vector<float>& x, double fs, const std::vector<Segment>& segmentsRawTime,
                       const Alignment& alignment, int lag, bool shares)
{
    FileStats st;
    st.name = name;
    st.alignment = alignment;
    st.sharesSegments = shares;
    st.silenceBands.fill (kMinDb);
    st.speechBands.fill (kMinDb);

    const auto kFiltered = kWeight (x, fs);
    double speechKSum = 0.0;
    double silenceSum = 0.0, speechSum = 0.0;
    size_t silenceCount = 0, speechCount = 0;
    std::vector<double> silenceFrames;
    std::vector<std::pair<size_t, size_t>> silenceRanges, speechRanges;
    const int h = frameLength (fs);

    for (auto s : segmentsRawTime)
    {
        s.startSec += (double) lag / fs;
        s.endSec += (double) lag / fs;
        st.segments.push_back (s);

        SegmentStat stat;
        size_t a = 0, b = 0;

        if (sampleRange (s, fs, x.size(), a, b))
        {
            double sum = 0.0, peak = 0.0;

            for (size_t i = a; i < b; ++i)
            {
                sum += (double) x[i] * x[i];
                peak = std::max (peak, (double) std::abs (x[i]));
            }

            stat.rmsDb = toDb (sum / (double) (b - a));
            stat.peakDb = peakToDb (peak);

            if (s.kind == SegKind::Silence)
            {
                silenceSum += sum;
                silenceCount += b - a;
                silenceRanges.emplace_back (a, b);

                for (size_t f = a; f + (size_t) h <= b; f += (size_t) h)
                {
                    double fsum = 0.0;

                    for (int k = 0; k < h; ++k)
                        fsum += (double) x[f + (size_t) k] * x[f + (size_t) k];

                    silenceFrames.push_back (toDb (fsum / h));
                }
            }
            else if (s.kind == SegKind::Speech)
            {
                speechSum += sum;
                speechCount += b - a;

                for (size_t i = a; i < b; ++i)
                    speechKSum += kFiltered[i] * kFiltered[i];

                speechRanges.emplace_back (a, b);
            }
        }

        st.segmentStats.push_back (stat);
    }

    if (silenceCount > 0)
    {
        st.silenceSec = (double) silenceCount / fs;
        st.silenceRmsDb = toDb (silenceSum / (double) silenceCount);
        st.silenceMedianFrameDb = percentile (silenceFrames, 0.5);
        st.silenceDigitalFraction = silenceFrames.empty() ? 0.0
            : (double) std::count_if (silenceFrames.begin(), silenceFrames.end(), [] (double v) { return v < kDigitalSilenceDb; }) / (double) silenceFrames.size();
        st.silenceBandsValid = bandLevels (x, fs, silenceRanges, st.silenceBands);
    }

    if (speechCount > 0)
    {
        st.speechSec = (double) speechCount / fs;
        st.speechRmsDb = toDb (speechSum / (double) speechCount);
        st.speechKDb = toDb (speechKSum / (double) speechCount);
        st.speechBandsValid = bandLevels (x, fs, speechRanges, st.speechBands);
    }

    return st;
}
} // namespace

CompareResult compareRecordings (const std::vector<float>& raw, const std::vector<float>& sonar, const std::vector<float>& ours,
                                 double fs, const std::vector<Segment>* segments, const std::vector<Segment>* sonarSegments)
{
    CompareResult result;
    result.sampleRate = fs;
    result.segmentsFromFile = segments != nullptr;
    result.sonarSegmentsFromFile = sonarSegments != nullptr;

    const auto rawSegments = segments != nullptr ? *segments : detectSegments (raw, fs);

    const auto oursAlign = measureAlignment (raw, ours, fs);
    const auto sonarAlign = measureAlignment (raw, sonar, fs);
    const int oursLag = oursAlign.confident ? oursAlign.lagSamples : 0; // oursはrawから作った音声（信頼できなければ同じ時間軸とみなす）
    const bool sonarShares = sonarSegments == nullptr && (segments != nullptr || sonarAlign.confident);
    const int sonarLag = sonarAlign.confident ? sonarAlign.lagSamples : 0;
    const auto sonarOwn = sonarSegments != nullptr ? *sonarSegments : detectSegments (sonar, fs);

    result.files[0] = measureFile ("raw", raw, fs, rawSegments, {}, 0, true);
    result.files[1] = measureFile ("sonar", sonar, fs, sonarShares ? rawSegments : sonarOwn, sonarAlign, sonarLag, sonarShares);
    result.files[2] = measureFile ("ours", ours, fs, rawSegments, oursAlign, oursLag, true);
    return result;
}

// ===== SECTION: レポート =====

namespace
{
juce::String num (double v, int width, int decimals = 1)
{
    const auto text = decimals > 0 ? juce::String (v, decimals) : juce::String ((int) std::lround (v)); // juce::String(double, 0)は桁数指定なし扱いのため
    return (v <= kMinDb + 1.0 ? juce::String ("---") : text).paddedLeft (' ', width);
}

juce::String signedNum (double v, int width)
{
    return (v > 0.0 ? "+" + juce::String (v, 1) : juce::String (v, 1)).paddedLeft (' ', width);
}

juce::String levelWithFlag (double db, int width)
{
    return (num (db, 0) + (db < kDigitalSilenceDb && db > kMinDb + 1.0 ? "*" : "")).paddedLeft (' ', width);
}

juce::String timeRange (const Segment& s)
{
    return (juce::String (s.startSec, 2) + "-" + juce::String (s.endSec, 2)).paddedRight (' ', 12);
}

// 区間の表。columns: ours/rawで同じ区間を並べる（sonarが別区間なら別表）。
void appendSegmentTable (juce::String& out, const juce::String& title, const std::vector<const FileStats*>& files)
{
    const auto& ref = *files.front();
    out << title << "\n";
    out << " #  区間(秒)      種類            ";

    for (auto* f : files)
        out << ("RMS " + f->name).paddedLeft (' ', 11) << ("peak " + f->name).paddedLeft (' ', 11);

    out << "\n";

    for (size_t i = 0; i < ref.segments.size(); ++i)
    {
        out << juce::String ((int) i + 1).paddedLeft (' ', 2) << "  " << timeRange (ref.segments[i]) << " "
            << juce::String (segKindId (ref.segments[i].kind)).paddedRight (' ', 15);

        for (auto* f : files)
            out << num (f->segmentStats[i].rmsDb, 11) << num (f->segmentStats[i].peakDb, 11);

        // 打鍵の区間は、rawに対する最後のファイルのピーク差（本アプリの処理による減衰量）を添える。
        if ((ref.segments[i].kind == SegKind::Impact || ref.segments[i].kind == SegKind::SpeechImpact) && files.size() >= 2)
            out << "   peak差(" << files.back()->name << "-" << ref.name << ") "
                << signedNum (files.back()->segmentStats[i].peakDb - ref.segmentStats[i].peakDb, 6) << " dB";

        out << "\n";
    }

    out << "\n";
}
} // namespace

juce::String formatReport (const CompareResult& r)
{
    juce::String out;
    const auto& raw = r.files[0];
    const auto& sonar = r.files[1];
    const auto& ours = r.files[2];

    out << juce::String::fromUTF8 ("# 実録音の比較（サンプルレート ") << juce::String (r.sampleRate, 0) << " Hz）\n";
    out << juce::String::fromUTF8 ("区間: ") << (r.segmentsFromFile ? juce::String::fromUTF8 ("区間ファイル") : juce::String::fromUTF8 ("生音声のエネルギーで自動判定"))
        << "\n\n";

    out << juce::String::fromUTF8 ("## 位置合わせ（相互相関、rawに対する遅れ。0.3以上で同じ信号とみなす）\n");

    for (auto* f : { &sonar, &ours })
    {
        const bool isOurs = f == &ours;
        out << "  " << f->name.paddedRight (' ', 6) << " lag " << juce::String (f->alignment.lagSamples).paddedLeft (' ', 6) << " samples ("
            << juce::String (1000.0 * f->alignment.lagSamples / r.sampleRate, 2) << " ms)  correlation " << juce::String (f->alignment.correlation, 3)
            << (f->alignment.confident ? juce::String::fromUTF8 ("  → 補正して比較")
                : isOurs ? juce::String::fromUTF8 ("  → 相関が低い（ノイズ除去が強く効いた無発話などでは正常）。rawから作った音声なのでlag 0（処理側で遅延補正済み）として扱う")
                         : juce::String::fromUTF8 ("  → 同じ信号ではない（別テイク）。補正せず、lag 0として扱う"))
            << "\n";
    }

    if (! sonar.sharesSegments)
        out << juce::String::fromUTF8 (r.sonarSegmentsFromFile ? "  sonarは別テイクとして、sonar用の区間ファイルの区間（sonar自身の時間軸）を使った。\n"
                                                              : "  sonarは別テイクとみなし、sonar自身のエネルギーで区間を自動判定した（時刻はraw・oursと対応しない）。\n");

    out << "\n";

    if (sonar.sharesSegments)
        appendSegmentTable (out, juce::String::fromUTF8 ("## 区間ごとのレベル [dBFS]"), { &raw, &sonar, &ours });
    else
    {
        appendSegmentTable (out, juce::String::fromUTF8 ("## 区間ごとのレベル [dBFS]（raw・ours。rawの区間）"), { &raw, &ours });
        appendSegmentTable (out, juce::String::fromUTF8 ("## 区間ごとのレベル [dBFS]（sonar。sonar自身の区間）"), { &sonar });
    }

    out << juce::String::fromUTF8 ("## 集計\n");
    out << "                                  " << raw.name.paddedLeft (' ', 9) << sonar.name.paddedLeft (' ', 9) << ours.name.paddedLeft (' ', 9) << "\n";

    out << juce::String::fromUTF8 ("  無声区間の長さ [s]              ");

    for (auto* f : { &raw, &sonar, &ours })
        out << num (f->silenceSec, 9, 2);

    out << juce::String::fromUTF8 ("\n  無声区間の残留雑音 RMS [dBFS]   ");

    for (auto* f : { &raw, &sonar, &ours })
        out << (f->silenceSec > 0.0 ? levelWithFlag (f->silenceRmsDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

    out << juce::String::fromUTF8 ("\n  同（10msフレームの中央値）      ");

    for (auto* f : { &raw, &sonar, &ours })
        out << (f->silenceSec > 0.0 ? levelWithFlag (f->silenceMedianFrameDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

    out << juce::String::fromUTF8 ("\n  同（-100dBFS未満のフレーム）[%] ");

    for (auto* f : { &raw, &sonar, &ours })
        out << (f->silenceSec > 0.0 ? num (100.0 * f->silenceDigitalFraction, 9, 0) : juce::String ("n/a").paddedLeft (' ', 9));

    out << juce::String::fromUTF8 ("\n  発話区間の長さ [s]              ");

    for (auto* f : { &raw, &sonar, &ours })
        out << num (f->speechSec, 9, 2);

    out << juce::String::fromUTF8 ("\n  発話区間のレベル RMS [dBFS]     ");

    for (auto* f : { &raw, &sonar, &ours })
        out << (f->speechSec > 0.0 ? num (f->speechRmsDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

    out << juce::String::fromUTF8 ("\n  発話と残留雑音の比 [dB]         ");

    for (auto* f : { &raw, &sonar, &ours })
    {
        if (f->speechSec > 0.0 && f->silenceSec > 0.0)
            out << (num (f->snrDb(), 8) + (f->silenceRmsDb < kDigitalSilenceDb ? ">" : " "));
        else
            out << juce::String ("n/a").paddedLeft (' ', 9);
    }

    out << "\n";

    // 発話区間のラウドネス（声量）。生に対する差が主指標。K特性はBS.1770の重み付け（ゲートなしの簡易版、絶対値はLUFSではない）。
    out << juce::String::fromUTF8 ("  発話区間のK特性重み付けパワー [dB]");

    for (auto* f : { &raw, &sonar, &ours })
        out << (f->speechSec > 0.0 ? num (f->speechKDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

    out << "\n";

    if (raw.speechSec > 0.0)
    {
        out << juce::String::fromUTF8 ("  生に対する差 [dB]  RMS (非加重)     ") << juce::String ("-").paddedLeft (' ', 7);

        for (auto* f : { &sonar, &ours })
            out << (f->speechSec > 0.0 ? signedNum (f->speechRmsDb - raw.speechRmsDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

        out << juce::String::fromUTF8 ("\n  生に対する差 [dB]  K特性重み付け    ") << juce::String ("-").paddedLeft (' ', 7);

        for (auto* f : { &sonar, &ours })
            out << (f->speechSec > 0.0 ? signedNum (f->speechKDb - raw.speechKDb, 9) : juce::String ("n/a").paddedLeft (' ', 9));

        out << "\n";

        if (ours.speechSec > 0.0)
        {
            const double d = ours.speechKDb - raw.speechKDb;
            out << juce::String::fromUTF8 ("  声量の判定（暫定基準: oursのK特性の差が -0.5dB 以上）: ") << (d >= -0.5 ? juce::String::fromUTF8 ("合格") : juce::String::fromUTF8 ("下回る（発話を小さくしている）")) << "\n";
        }
    }

    out << juce::String::fromUTF8 ("  * = デジタル無音（-100dBFS未満）。圧縮（AAC等）の影響で、この付近以下の比較は不正確。> = 下限（雑音がデジタル無音のため比は実際より小さい値）\n");

    if (raw.silenceSec < 1.0 || raw.speechSec < 1.0 || ours.silenceSec < 1.0 || ours.speechSec < 1.0)
        out << juce::String::fromUTF8 ("  注意: 無声区間または発話区間の合計が1秒未満のファイルがある。その値は参考にとどめる。\n");

    out << "\n";

    // 無声区間のスペクトル。
    out << juce::String::fromUTF8 ("## 無声区間の1/3オクターブスペクトル [dBFS]（帯域内のパワー）\n");
    out << juce::String::fromUTF8 ("  Hz        ") << raw.name.paddedLeft (' ', 9) << sonar.name.paddedLeft (' ', 9) << ours.name.paddedLeft (' ', 9) << "\n";

    for (int b = 0; b < kNumBands; ++b)
    {
        out << "  " << juce::String (kBandNominalHz[(size_t) b]).paddedRight (' ', 8);

        for (auto* f : { &raw, &sonar, &ours })
            out << (f->silenceBandsValid ? num (f->silenceBands[(size_t) b], 9) : juce::String ("n/a").paddedLeft (' ', 9));

        out << "\n";
    }

    out << "\n";

    // 発話区間の長時間平均スペクトルとの差。
    out << juce::String::fromUTF8 ("## 発話区間の長時間平均スペクトル（1/3オクターブ）。差の列は dB\n");
    out << juce::String::fromUTF8 ("  「差」は絶対値（レベル差を含む）、「形」は各列の平均（63Hz〜8kHz）を引いた値（EQの形だけを見る）。sonarが別テイクなら、内容の違いも含む統計的な比較。\n");
    out << juce::String::fromUTF8 ("  Hz        ") << raw.name.paddedLeft (' ', 8) << sonar.name.paddedLeft (' ', 8) << ours.name.paddedLeft (' ', 8)
        << juce::String::fromUTF8 ("  差 s-r   差 o-r   差 o-s    形 s-r   形 o-r   形 o-s") << "\n";

    const bool haveSpectra = raw.speechBandsValid && sonar.speechBandsValid && ours.speechBandsValid;

    if (! haveSpectra)
        out << juce::String::fromUTF8 ("  （発話区間がないか短い（170ms未満）ファイルがあるため表を出せない）\n");
    else
    {
        BandDb sr {}, orr {}, os {};
        double meanSr = 0.0, meanOr = 0.0, meanOs = 0.0;

        for (int b = 0; b < kNumBands; ++b)
        {
            const auto i = (size_t) b;
            sr[i] = sonar.speechBands[i] - raw.speechBands[i];
            orr[i] = ours.speechBands[i] - raw.speechBands[i];
            os[i] = ours.speechBands[i] - sonar.speechBands[i];
            meanSr += sr[i] / kNumBands;
            meanOr += orr[i] / kNumBands;
            meanOs += os[i] / kNumBands;
        }

        for (int b = 0; b < kNumBands; ++b)
        {
            const auto i = (size_t) b;
            out << "  " << juce::String (kBandNominalHz[i]).paddedRight (' ', 8) << num (raw.speechBands[i], 8) << num (sonar.speechBands[i], 8)
                << num (ours.speechBands[i], 8) << "  " << signedNum (sr[i], 7) << " " << signedNum (orr[i], 7) << " " << signedNum (os[i], 7) << "   "
                << signedNum (sr[i] - meanSr, 7) << " " << signedNum (orr[i] - meanOr, 7) << " " << signedNum (os[i] - meanOs, 7) << "\n";
        }

        out << juce::String::fromUTF8 ("  平均（全帯域のレベル差）      ") << "                          " << signedNum (meanSr, 7) << " " << signedNum (meanOr, 7) << " "
            << signedNum (meanOs, 7) << "\n";
    }

    return out;
}

// ===== SECTION: 処理 =====

void applyEqPreset (ProcessSettings& s, EqPreset preset)
{
    using T = EqType;

    switch (preset)
    {
        case EqPreset::Off:
            s.eqEnabled = false;
            break;

        case EqPreset::On:
            s.eqEnabled = true;
            break;

        case EqPreset::A2: // 自然なクリアさ（Params.hのkEqPresets）
        case EqPreset::A3: // 輪郭はっきり
        {
            const auto& spec = kEqPresets[preset == EqPreset::A2 ? 0 : 1];
            s.eqEnabled = true;
            s.eqBands = spec.bands;
            s.eqOutputGainDb = spec.outputGainDb;
            break;
        }

        case EqPreset::Sonar: // ユーザーの現在のSonarのEQの5バンド近似
            s.eqEnabled = true;
            s.eqBands = { { { true, T::LowShelf, 26.0f, -18.0f, 0.48f },
                            { true, T::Peak, 216.0f, 4.1f, 0.75f },
                            { true, T::Peak, 546.0f, -0.5f, 1.44f },
                            { true, T::Peak, 2062.0f, 4.1f, 0.70f },
                            { true, T::HighShelf, 5741.0f, -2.3f, 1.19f } } };
            s.eqOutputGainDb = 0.0f;
            break;
    }
}

// 音名（C〜B、#またはb、オクターブ。C4 = 60）か整数のMIDI番号を、MIDI番号（24〜96）へ。
static bool parseNoteName (const juce::String& token, float& midi)
{
    const auto t = token.trim();

    if (t.isEmpty())
        return false;

    int value = 0;

    if (t.containsOnly ("0123456789"))
    {
        if (t.length() > 3)
            return false;

        value = t.getIntValue();
    }
    else
    {
        static constexpr int kSemitone[7] = { 9, 11, 0, 2, 4, 5, 7 }; // A B C D E F G
        const int letter = (int) juce::CharacterFunctions::toUpperCase (t[0]) - 'A';

        if (letter < 0 || letter > 6)
            return false;

        int pos = 1, accidental = 0;

        if (t[pos] == '#')
            accidental = 1, ++pos;
        else if (t[pos] == 'b')
            accidental = -1, ++pos;

        auto octaveText = t.substring (pos);
        const bool negative = octaveText.startsWithChar ('-');

        if (negative)
            octaveText = octaveText.substring (1);

        if (octaveText.isEmpty() || octaveText.length() > 2 || ! octaveText.containsOnly ("0123456789"))
            return false;

        value = 12 * ((negative ? -1 : 1) * octaveText.getIntValue() + 1) + kSemitone[letter] + accidental;
    }

    if (value < 24 || value > 96)
        return false;

    midi = (float) value;
    return true;
}

bool parseNoteSequence (const juce::String& text, std::vector<std::vector<float>>& steps)
{
    juce::StringArray items;
    items.addTokens (text, ",", "");
    steps.clear();

    if (items.isEmpty() || items.size() > 64)
        return false;

    for (const auto& item : items)
    {
        juce::StringArray notes;
        notes.addTokens (item, "+", "");

        if (notes.isEmpty() || notes.size() > 6)
        {
            steps.clear();
            return false;
        }

        std::vector<float> step;

        for (const auto& n : notes)
        {
            float midi = 0.0f;

            if (! parseNoteName (n, midi))
            {
                steps.clear();
                return false;
            }

            step.push_back (midi);
        }

        steps.push_back (step);
    }

    return true;
}

namespace
{
// ExperimentVocoderを使うか。talkboxVocoderの明示（--talkbox-carrierを含む）か、製品のTalkbox（固定フレーズS4。D-028）では表せない設定
// （キャリアの種類・和音・有声度の下限・デチューン・オクターブ上・バンド数・高域・強調・子音）があるとき。どれもなければ、製品のTalkboxと同じ音になる。
bool usesVocoder (const ProcessSettings& s) noexcept
{
    return s.talkboxVocoder || s.talkboxCarrier != TalkboxCarrier::Follow || s.talkboxChord.size() != 1 || ! juce::approximatelyEqual (s.talkboxChord[0], 0.0f) || s.talkboxVoicingFloor > 0.0f
           || s.talkboxDetuneCents.size() != 1 || ! juce::approximatelyEqual (s.talkboxDetuneCents[0], 0.0f) || s.talkboxOctaveUpDb.has_value()
           || s.talkboxBands != 20 || ! juce::approximatelyEqual (s.talkboxHighHz, 7000.0f) || s.talkboxAirDb > 0.0f || s.talkboxConsonant > 0.0f;
}

bool usesExperimentChain (const ProcessSettings& s) noexcept
{
    return s.semitonesOverride.has_value() || s.formantOverride.has_value() || usesVocoder (s);
}

// ----- トークボックス実験その2（T-018第2段） -----
// 製品のTalkbox（src/core/Effects.cpp）と同じ帯域構成（変調側・キャリア側とも2段のバンドパス、全波整流の包絡、キャリア包絡で正規化、Talkbox::kOutputGain[低]）で、
// 次の4点だけを変えられる試聴用のボコーダー。製品のTalkboxはバンド数・キャリア（固定フレーズ・鋸波2本）が定数のため、実験は製品のクラスを変えずにここで行う。
//   1. キャリア = 鋸波の複数本（和音の音 x デチューン x オクターブ上）の和 + 白色雑音（有声度で混合。製品と同じ式）
//   2. バンド数（Qは間隔に合わせて(bands-1)/19倍）  3. 3〜8kHzの高域強調  4. 高域バンド（2.5kHz以上）だけ別の有声度（子音の摩擦音を雑音で鳴らす）
// 検証: 製品のトークボックス（S4）と同じ設定（20バンド・鋸波2本±10セント・固定フレーズ・有声度の下限0.8・子音0.6）は製品のTalkboxと同じ出力になる（テストX3b・M1l）。
struct VocoderConfig
{
    int bands = 20;
    float highHz = 7000.0f;
    float airDb = 0.0f;
    float consonant = 0.0f;
    std::vector<float> ratios { 1.0f }; // キャリアの鋸波ごとの周波数比
    std::vector<float> gains { 1.0f };  // 同じく振幅
};

class ExperimentVocoder
{
public:
    static constexpr double kLowHz = 120.0;
    static constexpr float kSplitHz = 2500.0f;      // これ以上のバンドが子音用のキャリアを使う
    static constexpr float kAirStartHz = 3000.0f, kAirFullHz = 8000.0f;

    // slotCountは、キャリアの音程を個別に指定できる音の数（固定フレーズの和音。通常は1）。鋸波の本数 = slotCount × cfg.ratios.size()。
    void prepare (double fs, int maxBlock, const VocoderConfig& cfg, int slotCount = 1)
    {
        config = cfg;
        sampleRate = fs;
        carrierLow.assign ((size_t) maxBlock, 0.0f);
        carrierHigh.assign ((size_t) maxBlock, 0.0f);
        scratchMod.assign ((size_t) maxBlock, 0.0f);
        phases.assign (cfg.ratios.size() * (size_t) slotCount, 0.0);
        jassert (cfg.ratios.size() == cfg.gains.size() && ! cfg.ratios.empty() && slotCount >= 1);

        double power = 0.0;
        for (const auto g : cfg.gains)
            power += (double) g * (double) g;
        power *= (double) slotCount;
        sumNorm = (float) (1.0 / std::sqrt (power));

        const double high = std::min ((double) cfg.highHz, fs * 0.4);
        const double ratio = std::pow (high / kLowHz, 1.0 / (double) (cfg.bands - 1));
        const float qScale = (float) (cfg.bands - 1) / 19.0f;
        bands = std::vector<Band> ((size_t) cfg.bands);

        for (int b = 0; b < cfg.bands; ++b)
        {
            auto& band = bands[(size_t) b];
            const double centre = kLowHz * std::pow (ratio, (double) b);

            for (int stage = 0; stage < 2; ++stage)
            {
                band.mod[(size_t) stage].coefficients = juce::dsp::IIR::Coefficients<float>::makeBandPass (fs, (float) centre, 3.0f * qScale);
                band.carrier[(size_t) stage].coefficients = juce::dsp::IIR::Coefficients<float>::makeBandPass (fs, (float) centre, 1.5f * qScale);
            }

            band.useHigh = cfg.consonant > 0.0f && centre >= (double) kSplitHz;
            const double w = std::clamp (std::log (centre / (double) kAirStartHz) / std::log ((double) kAirFullHz / (double) kAirStartHz), 0.0, 1.0);
            band.gain = std::pow (10.0f, cfg.airDb * (float) w / 20.0f);
            band.carrierEnvelope = 0.1f;
        }

        attack = (float) std::exp (-1.0 / (0.005 * fs));
        release = (float) std::exp (-1.0 / (0.020 * fs));
        carrierFreq.reset (fs, 0.005);
        carrierFreq.setCurrentAndTargetValue (110.0f);
        vLow.reset (fs, 0.005);
        vLow.setCurrentAndTargetValue (0.0f);
        vHigh.reset (fs, 0.005);
        vHigh.setCurrentAndTargetValue (0.0f);
    }

    // voicingFlooredは下限適用後（低域のキャリアと、consonant = 0 のときの高域）、voicingRawは検出器の値（consonant > 0 の高域へ混ぜる）。modulator == outでもよい。
    // slotHzを渡すと、キャリアの基本周波数はそれ（スロットごとにn個、スロット順に並べたサンプルごとの値。平滑・グライドは呼び出し側）になり、carrierHzは使わない。
    void process (const float* modulator, float* out, int n, float carrierHz, float voicingFloored, float voicingRaw, const float* slotHz = nullptr) noexcept
    {
        const float fMax = (float) (sampleRate * 0.25);
        carrierFreq.setTargetValue (juce::jlimit (40.0f, fMax, carrierHz));
        vLow.setTargetValue (juce::jlimit (0.0f, 1.0f, voicingFloored));
        vHigh.setTargetValue (juce::jlimit (0.0f, 1.0f, voicingFloored + config.consonant * (voicingRaw - voicingFloored)));
        const bool split = config.consonant > 0.0f;

        for (int i = 0; i < n; ++i)
        {
            const float f = carrierFreq.getNextValue();
            const float vl = vLow.getNextValue();
            const float vh = vHigh.getNextValue();
            float sum = 0.0f;

            const size_t perSlot = config.ratios.size();

            for (size_t k = 0; k < phases.size(); ++k)
            {
                const size_t slot = k / perSlot, r = k % perSlot;
                const float base = slotHz != nullptr ? slotHz[slot * (size_t) n + (size_t) i] : f;
                const float dt = juce::jlimit (40.0f, fMax, base * config.ratios[r]) / (float) sampleRate;
                const float t = (float) phases[k];
                sum += config.gains[r] * (2.0f * t - 1.0f - polyBlep (t, dt));
                phases[k] += (double) dt;
                if (phases[k] >= 1.0)
                    phases[k] -= 1.0;
            }

            sum *= sumNorm;
            const float noise = rng.nextFloat() * 2.0f - 1.0f;
            carrierLow[(size_t) i] = vl * sum + (1.0f - vl) * noise;
            carrierHigh[(size_t) i] = split ? vh * sum + (1.0f - vh) * noise : carrierLow[(size_t) i];
        }

        std::copy (modulator, modulator + n, scratchMod.begin());
        std::fill (out, out + n, 0.0f);

        for (auto& band : bands)
        {
            const float* carrier = band.useHigh ? carrierHigh.data() : carrierLow.data();
            float env = band.envelope, carrierEnv = band.carrierEnvelope;

            for (int i = 0; i < n; ++i)
            {
                const float m = band.mod[1].processSample (band.mod[0].processSample (scratchMod[(size_t) i]));
                const float rect = std::abs (m);
                const float coeff = rect > env ? attack : release;
                env = coeff * env + (1.0f - coeff) * rect;

                const float c = band.carrier[1].processSample (band.carrier[0].processSample (carrier[i]));
                const float cRect = std::abs (c);
                const float cCoeff = cRect > carrierEnv ? attack : release;
                carrierEnv = cCoeff * carrierEnv + (1.0f - cCoeff) * cRect;
                out[i] += band.gain * env * c / std::max (carrierEnv, 1.0e-5f);
            }

            band.envelope = env;
            band.carrierEnvelope = carrierEnv;
        }

        juce::FloatVectorOperations::multiply (out, Talkbox::kOutputGain[(size_t) TalkboxRange::Low], n); // 製品の音域「低」のゲインと同じ
    }

private:
    struct Band
    {
        std::array<juce::dsp::IIR::Filter<float>, 2> mod, carrier;
        float envelope = 0.0f, carrierEnvelope = 0.1f, gain = 1.0f;
        bool useHigh = false;
    };

    static float polyBlep (float t, float dt) noexcept
    {
        if (t < dt)
        {
            t /= dt;
            return t + t - t * t - 1.0f;
        }

        if (t > 1.0f - dt)
        {
            t = (t - 1.0f) / dt;
            return t * t + t + t + 1.0f;
        }

        return 0.0f;
    }

    VocoderConfig config;
    double sampleRate = 48000.0;
    std::vector<Band> bands;
    std::vector<double> phases;
    std::vector<float> carrierLow, carrierHigh, scratchMod;
    juce::SmoothedValue<float> carrierFreq, vLow, vHigh;
    juce::Random rng { 0x5eed };
    float sumNorm = 1.0f, attack = 0.0f, release = 0.0f;
};

// 検出f0を音階の最寄りの音へ量子化して保持する（補正時間ゼロ。ケロケロの補正と同じ考え方）。
// 検出器は有声と判定したときだけf0を更新する（無声・無音区間は直前の値のまま）ので、そのまま「無声区間は直前の音程を保つ」になる。
// 検出範囲外（誤検出の8倍音など）の値は無視する。音階の境目付近での往復は、kHysteresisSemitones超えて隣の音へ寄ったときだけ切り替えて抑える。
class QuantizedPitch
{
public:
    QuantizedPitch (TalkboxScale scale, int key, float spreadFactor) : root (key), spread (spreadFactor)
    {
        constexpr std::array<bool, 12> major { true, false, true, false, true, true, false, true, false, true, false, true };
        constexpr std::array<bool, 12> minor { true, false, true, true, false, true, false, true, true, false, true, false };
        allowed.fill (true);

        if (scale == TalkboxScale::Major)
            allowed = major;
        else if (scale == TalkboxScale::Minor)
            allowed = minor;
    }

    // 戻り値は量子化したキャリア周波数（Hz）。blockSecondsは前回の呼び出しからの時間（中心の追従用）。
    float update (float detectedHz, float blockSeconds) noexcept
    {
        if (detectedHz >= kMinHz && detectedHz <= kMaxHz)
        {
            const float measured = 69.0f + 12.0f * std::log2 (detectedHz / 440.0f);
            centre = note < 0 ? measured : centre + (1.0f - std::exp (-blockSeconds / kCentreSeconds)) * (measured - centre);
            const float m = centre + spread * (measured - centre);
            const int nearest = (int) std::lround (m);
            int best = nearest;
            float bestDist = 1.0e9f;

            for (int cand = nearest - 2; cand <= nearest + 2; ++cand)
                if (allowed[(size_t) (((cand - root) % 12 + 12) % 12)] && std::abs (m - (float) cand) < bestDist)
                {
                    best = cand;
                    bestDist = std::abs (m - (float) cand);
                }

            if (note < 0 || (best != note && bestDist + kHysteresisSemitones < std::abs (m - (float) note)))
                note = best;
        }

        return note < 0 ? kDefaultHz : 440.0f * std::exp2 (((float) note - 69.0f) / 12.0f);
    }

private:
    static constexpr float kMinHz = 60.0f, kMaxHz = 500.0f, kDefaultHz = 110.0f, kHysteresisSemitones = 0.2f, kCentreSeconds = 3.0f;
    std::array<bool, 12> allowed;
    int root = 0;
    float spread = 1.0f;
    float centre = 0.0f; // 検出音高（MIDIノート番号）のゆっくり追従する中心
    int note = -1;       // MIDIノート番号（未確定は-1）
};

// 固定フレーズ・キャリアの音程の発生器。声のf0には一切触れない（入力はsyllableの立ち上がり検出に使う包絡だけ）。
// free: ステップの境界はステップ長（60/bpm × stepBeats 秒、小数のサンプル数で累積。ドリフトなし）の整数倍のサンプル（切り上げ）。
// syllable: 低域（約800Hz以下。母音の有声部）の包絡が、直前の谷から約5dB以上持ち上がった点で次の音へ進める。無声子音（摩擦音）は低域が少ないので進めない。
//   最初の立ち上がりで先頭の音が鳴り（それまでも先頭の音）、立ち上がりの間隔は最短kMinIntervalSec（1つの音節の中の揺れで進めない）。声がない間は進まない。
// グライド: 音が切り替わるとき、MIDI音高の直線でglideSamplesかけて移る（0 = 階段）。
// スロット: 1ステップの音の数の最大値。音が少ないステップは巡回して埋める（スロットの音 = notes[slot % 音の数]）。
class PhraseSequencer
{
public:
    PhraseSequencer (const ProcessSettings& s, double fs, bool recordTraceFlag)
        : steps (s.talkboxSeq), syllable (s.talkboxAdvance == TalkboxAdvance::Syllable), recordTrace (recordTraceFlag)
    {
        jassert (! steps.empty());

        for (const auto& st : steps)
            slotCount = std::max (slotCount, (int) st.size());

        samplesPerStep = 60.0 / (double) s.talkboxBpm * (double) s.talkboxStepBeats * fs;
        glideSamples = (int) std::lround ((double) s.talkboxGlideMs * 0.001 * fs);
        nextBoundary = samplesPerStep;
        lpCoeff = (float) std::exp (-2.0 * juce::MathConstants<double>::pi * 800.0 / fs);
        attack = (float) std::exp (-1.0 / (0.003 * fs));
        release = (float) std::exp (-1.0 / (0.030 * fs));
        minIntervalSamples = (long long) std::lround (kMinIntervalSec * fs);
        current.assign ((size_t) slotCount, 0.0f);
        target.assign ((size_t) slotCount, 0.0f);
        increment.assign ((size_t) slotCount, 0.0f);
        trace.assign ((size_t) slotCount, {});
        setStep (0, true);
    }

    int slots() const noexcept { return slotCount; }

    // inputは声（マイク処理後）のn個。slotHzへスロット順（スロット0のn個、スロット1のn個…）で、サンプルごとのキャリア周波数（Hz）を書く。
    void process (const float* input, int n, float* slotHz)
    {
        for (int i = 0; i < n; ++i, ++clock)
        {
            if (syllable)
            {
                if (detectOnset (input[i]))
                {
                    onsets.push_back ((int) clock);

                    if (started)
                        setStep (stepIndex + 1, false);

                    started = true;
                }
            }
            else
            {
                while ((double) clock >= nextBoundary)
                {
                    setStep (stepIndex + 1, false);
                    nextBoundary += samplesPerStep;
                }
            }

            for (size_t k = 0; k < (size_t) slotCount; ++k)
            {
                if (remaining > 0)
                {
                    current[k] += increment[k];

                    if (remaining == 1)
                        current[k] = target[k];
                }

                slotHz[k * (size_t) n + (size_t) i] = 440.0f * std::exp2 ((current[k] - 69.0f) / 12.0f);

                if (recordTrace)
                    trace[k].push_back (current[k]);
            }

            if (remaining > 0)
                --remaining;
        }
    }

    const std::vector<int>& onsetList() const noexcept { return onsets; }
    const std::vector<std::vector<float>>& traceList() const noexcept { return trace; }

private:
    static constexpr double kMinIntervalSec = 0.09;
    static constexpr float kRiseRatio = 2.5f; // 約8dB（谷からこれだけ上がったら立ち上がり）
    static constexpr float kDipRatio = 1.8f;  // 約5dB（立ち上がったあと、ピークからこれだけ下がるまで次の立ち上がりを検出しない）
    static constexpr float kFloor = 0.003f;   // 低域の包絡がこれ（約-50dBFS）未満の立ち上がりは声とみなさない

    // 声の低域の包絡の立ち上がりを検出する。立ち上がり（谷からkRiseRatio倍）を検出したら、ピークからkDipRatio分下がる（音節の切れ目）まで待ってから再び検出する
    // （1つの音節の立ち上がりの途中で2回数えない）。
    bool detectOnset (float x) noexcept
    {
        lp = lpCoeff * lp + (1.0f - lpCoeff) * x;
        const float rect = std::abs (lp);
        const float coeff = rect > env ? attack : release;
        env = coeff * env + (1.0f - coeff) * rect;

        if (! armed)
        {
            peak = std::max (peak, env);

            if (env * kDipRatio < peak)
            {
                armed = true;
                valley = env;
            }

            return false;
        }

        valley = std::min (valley, env);

        if (env > kFloor && env > kRiseRatio * std::max (valley, 1.0e-5f) && clock - lastOnset >= minIntervalSamples)
        {
            lastOnset = clock;
            armed = false;
            peak = env;
            return true;
        }

        return false;
    }

    // 音の切り替え。idxはステップ番号（巡回）。immediateなら現在値も即座に移す。
    void setStep (long long idx, bool immediate)
    {
        stepIndex = idx;
        const auto& notes = steps[(size_t) (idx % (long long) steps.size())];

        for (size_t k = 0; k < (size_t) slotCount; ++k)
        {
            target[k] = notes[k % notes.size()];

            if (immediate || glideSamples <= 0)
            {
                current[k] = target[k];
                increment[k] = 0.0f;
            }
            else
            {
                increment[k] = (target[k] - current[k]) / (float) glideSamples;
            }
        }

        remaining = immediate || glideSamples <= 0 ? 0 : glideSamples;
    }

    std::vector<std::vector<float>> steps;
    bool syllable = false, recordTrace = false, started = false, armed = true;
    int slotCount = 1, glideSamples = 0, remaining = 0;
    double samplesPerStep = 0.0, nextBoundary = 0.0;
    long long clock = 0, stepIndex = 0, lastOnset = -1000000000LL, minIntervalSamples = 0;
    std::vector<float> current, target, increment;
    std::vector<std::vector<float>> trace;
    std::vector<int> onsets;
    float lpCoeff = 0.0f, attack = 0.0f, release = 0.0f, lp = 0.0f, env = 0.0f, valley = 1.0f, peak = 0.0f;
};

// 試聴用の経路。Engineのプリセット表を通さずに、移調量・フォルマント係数・トークボックスのキャリアを自由に決める。
// 並びは製品のEngineと同じ: マイク処理（Engine A） → ピッチ検出 → シフター → トークボックス → 層1（Engine B: リバーブ・ゲイン・リミッター）。
// Engine A・Bはどちらもプリセット ノーマル・ピッチ0（シフターは休止）で、Aはマイク処理だけ、Bは層1だけを使う。
class ExperimentChain
{
public:
    ExperimentChain (double fs, int block, const ProcessSettings& settings) : s (settings), sampleRateForQuantizer (fs)
    {
        const auto& spec = kPresets[(size_t) s.preset];
        semitones = (float) s.pitch + s.semitonesOverride.value_or (spec.semitones);
        formant = s.formantOverride.value_or (spec.formant);
        talk = s.preset == Preset::Talkbox;
        vocoderOn = usesVocoder (s);
        run = ! juce::approximatelyEqual (semitones, 0.0f) || ! juce::approximatelyEqual (formant, 1.0f);

        layer1 = std::make_unique<Engine>();
        auto& p = layer1->params();
        p.preset.store ((int) Preset::Normal);
        p.pitch.store (0);
        p.gainDb.store (s.gainDb + spec.gainDb); // プリセットの声量補正は、移調量を上書きしても表の値のまま足す（Engineは層1ゲインに足して掛ける）
        p.reverb.store (s.reverb);
        p.enabled.store (true);
        p.nrEnabled.store (false);
        p.eqEnabled.store (false);
        layer1->prepare ({ fs, block });

        shifter.prepare (fs, block);
        detector.prepare (fs, block);

        if (talk && ! vocoderOn)
            talkbox.prepare (fs, block); // 製品のTalkbox（固定フレーズS4）。実験の設定がないとき

        if (talk && vocoderOn)
        {
            VocoderConfig cfg;
            cfg.bands = s.talkboxBands;
            cfg.highHz = s.talkboxHighHz;
            cfg.airDb = s.talkboxAirDb;
            cfg.consonant = s.talkboxConsonant;
            cfg.ratios.clear();
            cfg.gains.clear();

            for (const auto chordSemis : s.talkboxChord)
                for (const auto cents : s.talkboxDetuneCents)
                {
                    cfg.ratios.push_back (std::exp2 (chordSemis / 12.0f + cents / 1200.0f));
                    cfg.gains.push_back (1.0f);

                    if (s.talkboxOctaveUpDb.has_value())
                    {
                        cfg.ratios.push_back (2.0f * cfg.ratios.back());
                        cfg.gains.push_back (juce::Decibels::decibelsToGain (*s.talkboxOctaveUpDb));
                    }
                }

            if (s.talkboxCarrier == TalkboxCarrier::Sequence)
            {
                sequencer = std::make_unique<PhraseSequencer> (s, fs, s.traceSequence);
                slotHz.assign ((size_t) sequencer->slots() * (size_t) block, 0.0f);
            }

            vocoder.prepare (fs, block, cfg, sequencer != nullptr ? sequencer->slots() : 1);
        }

    }

    // bufはマイク処理後の1ブロック。その場で書き換える。
    void process (float* buf, int n) noexcept
    {
        float hz = 0.0f, voicing = 0.0f;

        if (talk)
        {
            detector.process (buf, n);
            hz = detector.getFrequencyHz();
            voicing = std::max (detector.getVoicing(), s.talkboxVoicingFloor);
        }

        shifter.setTarget (run, semitones, formant);
        shifter.process (buf, buf, n);

        if (talk)
        {
            const float pitchRatio = std::exp2 ((float) s.pitch / 12.0f);

            if (vocoderOn)
            {
                // 実験用のキャリア。110Hzは一度も有声にならないうちの既定値。Followのキャリア = 検出f0 × 2^(層1ピッチ/12)（D-028より前の製品の動作）、Fixedは絶対値（層1ピッチを掛けない）。
                const float base = s.talkboxCarrier == TalkboxCarrier::Fixed       ? s.talkboxFixedHz
                                   : s.talkboxCarrier == TalkboxCarrier::Quantized ? quantizer.update (hz, (float) n / (float) sampleRateForQuantizer) * pitchRatio
                                                                                   : (hz > 0.0f ? hz : 110.0f) * pitchRatio;

                // 固定フレーズ: キャリアの音程は音列だけで決まる（検出したf0は使わない。有声度だけ検出器の値）。
                if (sequencer != nullptr)
                    sequencer->process (buf, n, slotHz.data());

                vocoder.process (buf, buf, n, base, voicing, detector.getVoicing(), sequencer != nullptr ? slotHz.data() : nullptr);
            }
            else
            {
                talkbox.process (buf, buf, n, pitchRatio, s.talkboxRange, detector.getVoicing());
            }
        }

        layer1->process (buf, n);
    }

    const PhraseSequencer* phrase() const noexcept { return sequencer.get(); }
    int shifterLatencySamples() const noexcept { return shifter.getLatencySamples(); }
    std::uint32_t errorFlags() const noexcept { return layer1->getErrorFlags(); }

private:
    ProcessSettings s;
    float semitones = 0.0f, formant = 1.0f;
    bool talk = false, run = false, vocoderOn = false;
    std::unique_ptr<Engine> layer1;
    PitchShifter shifter;
    PitchDetector detector;
    Talkbox talkbox;
    ExperimentVocoder vocoder;
    std::unique_ptr<PhraseSequencer> sequencer;
    std::vector<float> slotHz;
    QuantizedPitch quantizer { s.talkboxScale, s.talkboxKey, s.talkboxSpread };
    double sampleRateForQuantizer = 48000.0;
};
} // namespace

ProcessResult processAudio (const std::vector<float>& input, double fs, const ProcessSettings& s)
{
    ProcessResult result;
    const int block = std::max (1, (int) std::lround (fs * kFrameSec));
    const bool experiment = usesExperimentChain (s);

    Engine engine;
    auto& p = engine.params();
    // 試聴用の経路ではEngine Aはマイク処理だけ（プリセット ノーマル・ゲイン0・ピッチ0・リバーブ0）。層1は後段のEngine Bが担う。
    p.preset.store (experiment ? (int) Preset::Normal : (int) s.preset);
    p.gainDb.store (experiment ? 0.0f : s.gainDb);
    p.pitch.store (experiment ? 0 : s.pitch);
    p.reverb.store (experiment ? 0.0f : s.reverb);
    p.enabled.store (true);
    p.talkboxRange.store ((int) s.talkboxRange);
    p.nrEnabled.store (s.nrEnabled);
    p.nrBackground.store (s.nrBackground);
    p.nrImpact.store (s.nrImpact);
    p.nearThresholdDb.store (s.nearThresholdDb);
    p.eqEnabled.store (s.eqEnabled);
    p.eqOutputGainDb.store (s.eqOutputGainDb);
    p.deEssEnabled.store (s.deEssEnabled);
    p.deEssHz.store (s.deEssHz);
    p.deEssMaxDb.store (s.deEssMaxDb);

    for (size_t i = 0; i < s.eqBands.size(); ++i)
        p.eqBands[i].store (s.eqBands[i]);

    engine.prepare ({ fs, block }); // パラメータを先に設定する（Engine::prepareがゲインの初期値に使うため）

    const int latency = s.nrEnabled ? engine.debugNoiseReducer().getDelaySamples() : 0;
    result.latencySamples = latency;

    std::unique_ptr<ExperimentChain> chain;

    if (experiment)
        chain = std::make_unique<ExperimentChain> (fs, block, s);

    // シフターが動くときは、その遅延（約120ms）ぶんの無音を末尾に足して流し、遅延を取り除く。シフターを使わない設定では従来どおり。
    const bool shifterMayRun = experiment || shifterShouldRun (s.preset, s.pitch);
    const size_t tail = shifterMayRun ? (size_t) std::lround (0.3 * fs) : 0;

    // 入力の後ろに遅延ぶんの無音を足して流し、先頭のlatencyサンプルを捨てる（入力と同じ長さ・同じ位置）。
    const size_t total = input.size() + (size_t) latency + tail;
    const size_t padded = (total + (size_t) block - 1) / (size_t) block * (size_t) block;
    std::vector<float> buf (padded, 0.0f);
    std::copy (input.begin(), input.end(), buf.begin());

    int prevClosed = 0, prevImpact = 0;

    for (size_t pos = 0; pos < padded; pos += (size_t) block)
    {
        engine.process (buf.data() + pos, block);

        if (chain != nullptr)
            chain->process (buf.data() + pos, block);

        const int closed = engine.debugNoiseReducer().getGateClosedSampleCount();
        const int impact = engine.debugNoiseReducer().getImpactAttenuatedSampleCount();
        const bool counted = closed >= prevClosed && impact >= prevImpact; // reset（異常時）で累計が戻ったブロックは数えない
        result.blocks.push_back ({ ((double) pos - latency) / fs, block, counted ? closed - prevClosed : 0, counted ? impact - prevImpact : 0 });
        prevClosed = closed;
        prevImpact = impact;
    }

    result.shifterLatencySamples = chain != nullptr ? chain->shifterLatencySamples() : engine.getShifterLatencySamples();
    jassert ((size_t) (latency + result.shifterLatencySamples) + input.size() <= padded); // 末尾の無音（0.3秒）が遅延より長い

    const size_t drop = std::min (padded, (size_t) (latency + result.shifterLatencySamples));
    result.output.assign (buf.begin() + (long) drop, buf.begin() + (long) std::min (padded, drop + input.size()));
    result.output.resize (input.size(), 0.0f);

    if (chain != nullptr && chain->phrase() != nullptr)
    {
        for (const auto onset : chain->phrase()->onsetList())
            if ((size_t) onset < input.size())
                result.sequenceOnsets.push_back (onset);

        if (s.traceSequence)
            for (const auto& slot : chain->phrase()->traceList())
                result.sequenceSlotMidi.emplace_back (slot.begin(), slot.begin() + (long) std::min (slot.size(), input.size()));
    }

    result.errorFlags = engine.getErrorFlags() | (chain != nullptr ? chain->errorFlags() : 0u);
    result.underflowCount = engine.debugNoiseReducer().getUnderflowCount();
    return result;
}

// ===== SECTION: コマンド =====

namespace
{
struct ParsedArgs
{
    juce::StringArray positional;
    juce::StringPairArray options;
    juce::String error;
};

ParsedArgs parseArgs (const juce::StringArray& args, const juce::StringArray& valueOptions, const juce::StringArray& flagOptions = {})
{
    ParsedArgs parsed;

    for (int i = 0; i < args.size(); ++i)
    {
        if (! args[i].startsWith ("--"))
            parsed.positional.add (args[i]);
        else if (flagOptions.contains (args[i]))
            parsed.options.set (args[i], "1");
        else if (valueOptions.contains (args[i]) && i + 1 < args.size())
        {
            parsed.options.set (args[i], args[i + 1]);
            ++i;
        }
        else
        {
            parsed.error = "unknown option or missing value: " + args[i];
            return parsed;
        }
    }

    return parsed;
}

void print (const juce::String& s)
{
    std::fputs (s.toRawUTF8(), stdout);
    std::fflush (stdout);
}

// エラーメッセージ（末尾に改行を付ける）と、必要なら使い方を標準エラーへ出す。
void printError (const juce::String& message, const char* usage = nullptr)
{
    if (message.isNotEmpty())
        std::fprintf (stderr, "%s\n", message.toRawUTF8());

    if (usage != nullptr)
        std::fputs (usage, stderr);
}

// 0〜1の数値だけを受け付ける（数値でない・範囲外はfalse）。
bool parseUnit (const juce::String& text, float& out)
{
    const auto utf8 = text.trim().toStdString();
    char* end = nullptr;
    const double v = std::strtod (utf8.c_str(), &end);

    if (utf8.empty() || end == utf8.c_str() || *end != '\0' || ! (v >= 0.0 && v <= 1.0))
        return false;

    out = (float) v;
    return true;
}

// lo〜hiの数値だけを受け付ける（数値でない・範囲外・非有限はfalse）。
bool parseRange (const juce::String& text, double lo, double hi, double& out)
{
    const auto utf8 = text.trim().toStdString();
    char* end = nullptr;
    const double v = std::strtod (utf8.c_str(), &end);

    if (utf8.empty() || end == utf8.c_str() || *end != '\0' || ! (v >= lo && v <= hi))
        return false;

    out = v;
    return true;
}

// 区間ファイルの時刻が音声の長さを超えていたら警告する（処理は続ける。台本と別の録音を指定した取り違えの検出用）。
void warnSegmentsBeyond (const std::vector<Segment>& segs, double durationSec, const char* label)
{
    for (const auto& s : segs)
        if (s.endSec > durationSec + 0.01)
        {
            printError (juce::String ("warning: ") + label + " has a segment ending at " + juce::String (s.endSec, 2) + " s, beyond the audio length ("
                        + juce::String (durationSec, 2) + " s). Is it the right file?");
            return;
        }
}

bool loadSegmentsFile (const juce::String& path, std::vector<Segment>& segs, juce::String& error)
{
    const juce::File file (juce::File::getCurrentWorkingDirectory().getChildFile (path));

    if (! file.existsAsFile())
    {
        error = "segments file not found: " + file.getFullPathName();
        return false;
    }

    return parseSegments (file.loadFileAsString(), segs, error);
}

double rmsOf (const std::vector<float>& x, long a, long b)
{
    a = std::max (a, 0L);
    b = std::min (b, (long) x.size());

    if (b <= a)
        return kMinDb;

    double sum = 0.0;

    for (long i = a; i < b; ++i)
        sum += (double) x[(size_t) i] * x[(size_t) i];

    return toDb (sum / (double) (b - a));
}
} // namespace

int runProcessWav (const juce::StringArray& args)
{
    const auto parsed = parseArgs (args,
                                   { "--bg", "--impact", "--near-db", "--eq", "--eq-gain", "--deess", "--deess-hz", "--deess-db", "--nr", "--settings", "--segments", "--trace", "--preset", "--gain", "--pitch", "--reverb",
                                     "--semitones", "--formant", "--talkbox-carrier", "--talkbox-hz", "--talkbox-chord", "--talkbox-voicing-floor",
                                     "--talkbox-scale", "--talkbox-key", "--talkbox-spread", "--talkbox-detune", "--talkbox-octave-up", "--talkbox-bands", "--talkbox-high-hz",
                                     "--talkbox-air-db", "--talkbox-consonant", "--talkbox-seq", "--talkbox-bpm", "--talkbox-step", "--talkbox-advance", "--talkbox-glide", "--talkbox-range" },
                                   { "--float" });
    const char* usage = "usage: VoiceChangeTests --process-wav <in.wav> <out.wav> [--bg 0.65] [--impact 0.15] [--near-db -60..-15 (-60 = off)] [--nr on|off] [--eq on|off|a2|a3|sonar] [--eq-gain -12..12]\n"
                        "                                     [--deess on|off] [--deess-hz 2000..9000] [--deess-db 0..12]   (de-esser after the EQ; default OFF, 3400 Hz, 6 dB)\n"
                        "                                     [--settings <VoiceChange.settings>] [--segments <file>] [--trace <csv>] [--float]\n"
                        "                                     [--preset normal|echo|helium|minion|giant|kerokero|robot|talkbox] [--gain -20..20] [--pitch -36..36] [--reverb 0..1]\n"
                        "                                     [--semitones -48..48] [--formant 0.25..4]   (audition: override the preset's values; normal/helium/minion/giant/talkbox)\n"
                        "                                     [--talkbox-range low|high]   (talkbox: the product's fixed phrase (D-028); not with the experiment options below)\n"
                        "                                     [--talkbox-carrier follow|fixed|quantized] [--talkbox-hz 40..1000] [--talkbox-chord 0,4,7] [--talkbox-voicing-floor 0..1]   (audition: talkbox only; any of these selects the experimental vocoder)\n"
                        "                                     [--talkbox-scale chromatic|major|minor] [--talkbox-key 0..11] [--talkbox-spread 0.5..4]   (quantized carrier only; key 0 = C)\n"
                        "                                     [--talkbox-detune -12,0,12] [--talkbox-octave-up -24..0] [--talkbox-bands 8..48] [--talkbox-high-hz 4000..12000]\n"
                        "                                     [--talkbox-air-db 0..12] [--talkbox-consonant 0..1]   (audition: talkbox vocoder experiments)\n"
                        "                                     [--talkbox-carrier sequence --talkbox-seq G2,Bb2,D3+F3,43 [--talkbox-bpm 60..200] [--talkbox-step 0.0625..4]\n"
                        "                                      [--talkbox-advance free|syllable] [--talkbox-glide 0..500]]   (fixed phrase carrier; notes: C4 = 60, '+' joins a chord; bpm/step with free only)\n";

    if (! parsed.error.isEmpty() || parsed.positional.size() != 2)
    {
        printError (parsed.error, usage);
        return 2;
    }

    const auto cwd = juce::File::getCurrentWorkingDirectory();
    const auto inFile = cwd.getChildFile (parsed.positional[0]);
    const auto outFile = cwd.getChildFile (parsed.positional[1]);
    juce::String error;

    // 入力を上書きしない（writeWavは既存ファイルを上書きする）。シンボリックリンク経由も同一とみなす。
    if (inFile == outFile || inFile.getLinkedTarget() == outFile.getLinkedTarget())
    {
        printError ("input and output are the same file: " + inFile.getFullPathName());
        return 2;
    }

    // 設定: 既定（ノイズ除去ON、背景・インパクトは本アプリの初期値、EQ OFF）→ 設定ファイル → オプション、の順に上書きする。
    ProcessSettings settings;

    if (parsed.options.containsKey ("--settings"))
    {
        const auto settingsFile = cwd.getChildFile (parsed.options["--settings"]);

        if (! settingsFile.existsAsFile())
        {
            printError ("settings file not found: " + settingsFile.getFullPathName());
            return 2;
        }

        // PropertiesFile（juce_data_structures）が書くXML（<PROPERTIES><VALUE name= val=/>）をPropertySetへ読む。
        const auto xml = juce::XmlDocument::parse (settingsFile);

        if (xml == nullptr || ! xml->hasTagName ("PROPERTIES"))
        {
            printError ("cannot parse settings file: " + settingsFile.getFullPathName());
            return 2;
        }

        juce::PropertySet props;
        props.restoreFromXml (*xml);
        const auto saved = loadSettings (props);
        settings.nrEnabled = saved.nrEnabled;
        settings.nrBackground = saved.nrBackground;
        settings.nrImpact = saved.nrImpact;
        settings.nearThresholdDb = saved.nearThresholdDb;
        settings.eqEnabled = saved.eqEnabled;
        settings.eqBands = saved.eqBands;
        settings.eqOutputGainDb = saved.eqOutputGainDb;
        settings.deEssEnabled = saved.deEssEnabled;
        settings.deEssHz = saved.deEssHz;
        settings.deEssMaxDb = saved.deEssMaxDb;
    }

    auto readUnit = [&] (const char* key, float& target)
    {
        if (! parsed.options.containsKey (key) || parseUnit (parsed.options[key], target))
            return true;

        printError (juce::String (key) + " must be a number from 0 to 1: " + parsed.options[key]);
        return false;
    };

    if (! readUnit ("--bg", settings.nrBackground) || ! readUnit ("--impact", settings.nrImpact))
        return 2;

    if (parsed.options.containsKey ("--nr"))
    {
        const auto v = parsed.options["--nr"].toLowerCase();

        if (v != "on" && v != "off")
        {
            printError ("--nr must be on or off");
            return 2;
        }

        settings.nrEnabled = v == "on";
    }

    if (parsed.options.containsKey ("--eq"))
    {
        const auto v = parsed.options["--eq"].toLowerCase();

        if (v == "on")       applyEqPreset (settings, EqPreset::On);
        else if (v == "off") applyEqPreset (settings, EqPreset::Off);
        else if (v == "a2")  applyEqPreset (settings, EqPreset::A2);
        else if (v == "a3")  applyEqPreset (settings, EqPreset::A3);
        else if (v == "sonar") applyEqPreset (settings, EqPreset::Sonar);
        else
        {
            printError ("--eq must be on, off, a2, a3 or sonar");
            return 2;
        }
    }

    // 出力ゲイン（dB）。--eqのプリセットや設定ファイルの値を上書きする（ゲインを振って声量を測るため）。
    if (parsed.options.containsKey ("--eq-gain"))
    {
        const auto utf8 = parsed.options["--eq-gain"].trim().toStdString();
        char* end = nullptr;
        const double v = std::strtod (utf8.c_str(), &end);

        if (utf8.empty() || end == utf8.c_str() || *end != '\0' || ! (v >= -(double) kEqMaxOutputGainDb && v <= (double) kEqMaxOutputGainDb))
        {
            printError ("--eq-gain must be a number from -12 to 12: " + parsed.options["--eq-gain"]);
            return 2;
        }

        settings.eqOutputGainDb = (float) v;
    }

    // ディエッサー。--deessがなくても--deess-hz・--deess-dbは値だけ上書きする（設定ファイルのOFFのままなら鳴らない）。
    if (parsed.options.containsKey ("--deess"))
    {
        const auto v = parsed.options["--deess"].toLowerCase();

        if (v != "on" && v != "off")
        {
            printError ("--deess must be on or off");
            return 2;
        }

        settings.deEssEnabled = v == "on";
    }

    // 層1・層2（試聴用）。--semitones・--formant・--pitchは製品の範囲（層1ピッチ±24など）を超えてよい。ツールの範囲外は終了コード2。
    if (parsed.options.containsKey ("--preset"))
    {
        const auto id = parsed.options["--preset"].trim();
        bool found = false;

        for (size_t i = 0; i < kPresets.size() && ! found; ++i)
            if (id.equalsIgnoreCase (kPresets[i].id))
            {
                settings.preset = static_cast<Preset> (i);
                found = true;
            }

        if (! found)
        {
            printError ("--preset must be normal, echo, helium, minion, giant, kerokero, robot or talkbox: " + parsed.options["--preset"]);
            return 2;
        }
    }

    auto readNumber = [&] (const char* key, double lo, double hi, double& target)
    {
        if (! parsed.options.containsKey (key) || parseRange (parsed.options[key], lo, hi, target))
            return true;

        printError (juce::String (key) + " must be a number from " + juce::String (lo) + " to " + juce::String (hi) + ": " + parsed.options[key]);
        return false;
    };

    {
        double nearDb = settings.nearThresholdDb;

        if (! readNumber ("--near-db", kNearThresholdDefaultDb, kNearThresholdMaxDb, nearDb))
            return 2;

        settings.nearThresholdDb = (float) std::round (nearDb);
    }

    {
        double deEssHz = settings.deEssHz, deEssDb = settings.deEssMaxDb;

        if (! readNumber ("--deess-hz", kDeEssMinHz, kDeEssMaxHz, deEssHz) || ! readNumber ("--deess-db", 0.0, kDeEssMaxDbLimit, deEssDb))
            return 2;

        settings.deEssHz = (float) deEssHz;
        settings.deEssMaxDb = (float) deEssDb;
    }

    {
        double gain = settings.gainDb, pitch = settings.pitch, reverb = settings.reverb, semitones = 0.0, formant = 1.0, fixedHz = settings.talkboxFixedHz,
               voicingFloor = settings.talkboxVoicingFloor;

        if (! readNumber ("--gain", -20.0, 20.0, gain) || ! readNumber ("--pitch", -kMaxToolPitch, kMaxToolPitch, pitch) || ! readNumber ("--reverb", 0.0, 1.0, reverb)
            || ! readNumber ("--semitones", -kMaxToolSemitones, kMaxToolSemitones, semitones) || ! readNumber ("--formant", kMinToolFormant, kMaxToolFormant, formant)
            || ! readNumber ("--talkbox-hz", 40.0, 1000.0, fixedHz) || ! readNumber ("--talkbox-voicing-floor", 0.0, 1.0, voicingFloor))
            return 2;

        // トークボックスの実験その2の数値。指定されたものだけ反映し、1つでも指定するとExperimentVocoderを使う。
        double key = 0.0, spread = 1.0, octaveUp = 0.0, bands = settings.talkboxBands, highHz = settings.talkboxHighHz, airDb = 0.0, consonant = 0.0;

        if (! readNumber ("--talkbox-key", 0.0, 11.0, key) || ! readNumber ("--talkbox-spread", 0.5, 4.0, spread) || ! readNumber ("--talkbox-octave-up", -24.0, 0.0, octaveUp) || ! readNumber ("--talkbox-bands", 8.0, 48.0, bands)
            || ! readNumber ("--talkbox-high-hz", 4000.0, 12000.0, highHz) || ! readNumber ("--talkbox-air-db", 0.0, 12.0, airDb)
            || ! readNumber ("--talkbox-consonant", 0.0, 1.0, consonant))
            return 2;

        if (! juce::approximatelyEqual (std::floor (key), key) || ! juce::approximatelyEqual (std::floor (bands), bands))
        {
            printError ("--talkbox-key and --talkbox-bands must be integers");
            return 2;
        }

        settings.talkboxKey = (int) key;
        settings.talkboxSpread = (float) spread;
        settings.talkboxBands = (int) bands;
        settings.talkboxHighHz = (float) highHz;
        settings.talkboxAirDb = (float) airDb;
        settings.talkboxConsonant = (float) consonant;

        if (parsed.options.containsKey ("--talkbox-octave-up"))
            settings.talkboxOctaveUpDb = (float) octaveUp;

        for (const char* k : { "--talkbox-key", "--talkbox-spread", "--talkbox-bands", "--talkbox-high-hz", "--talkbox-air-db", "--talkbox-consonant", "--talkbox-octave-up", "--talkbox-detune",
                               "--talkbox-scale", "--talkbox-carrier" })
            if (parsed.options.containsKey (k))
                settings.talkboxVocoder = true;

        if (! juce::approximatelyEqual (std::floor (pitch), pitch))
        {
            printError ("--pitch must be an integer number of semitones: " + parsed.options["--pitch"]);
            return 2;
        }

        settings.gainDb = (float) gain;
        settings.pitch = (int) pitch;
        settings.reverb = (float) reverb;
        settings.talkboxFixedHz = (float) fixedHz;
        settings.talkboxVoicingFloor = (float) voicingFloor;

        if (parsed.options.containsKey ("--semitones"))
            settings.semitonesOverride = (float) semitones;

        if (parsed.options.containsKey ("--formant"))
            settings.formantOverride = (float) formant;
    }

    if (parsed.options.containsKey ("--talkbox-carrier"))
    {
        const auto v = parsed.options["--talkbox-carrier"].toLowerCase();

        if (v != "follow" && v != "fixed" && v != "quantized" && v != "sequence")
        {
            printError ("--talkbox-carrier must be follow, fixed, quantized or sequence");
            return 2;
        }

        settings.talkboxCarrier = v == "fixed"       ? TalkboxCarrier::Fixed
                                  : v == "quantized" ? TalkboxCarrier::Quantized
                                  : v == "sequence"  ? TalkboxCarrier::Sequence
                                                     : TalkboxCarrier::Follow;
    }

    if (parsed.options.containsKey ("--talkbox-range"))
    {
        const auto v = parsed.options["--talkbox-range"].toLowerCase();

        if (v != "low" && v != "high")
        {
            printError ("--talkbox-range must be low or high");
            return 2;
        }

        settings.talkboxRange = talkboxRangeFromId (v);
    }

    if (parsed.options.containsKey ("--talkbox-scale"))
    {
        const auto v = parsed.options["--talkbox-scale"].toLowerCase();

        if (v != "chromatic" && v != "major" && v != "minor")
        {
            printError ("--talkbox-scale must be chromatic, major or minor");
            return 2;
        }

        settings.talkboxScale = v == "major" ? TalkboxScale::Major : v == "minor" ? TalkboxScale::Minor : TalkboxScale::Chromatic;
    }

    if (parsed.options.containsKey ("--talkbox-detune"))
    {
        // セントのコンマ区切り（1〜4個、各-50〜50）。例: -12,0,12（3本のスーパーソウ）。
        juce::StringArray items;
        items.addTokens (parsed.options["--talkbox-detune"], ",", "");
        std::vector<float> cents;

        for (const auto& item : items)
        {
            double v = 0.0;

            if (! parseRange (item, -50.0, 50.0, v))
            {
                cents.clear();
                break;
            }

            cents.push_back ((float) v);
        }

        if (cents.empty() || cents.size() > 4)
        {
            printError ("--talkbox-detune must be 1 to 4 cent offsets from -50 to 50 separated by commas (e.g. -12,0,12): " + parsed.options["--talkbox-detune"]);
            return 2;
        }

        settings.talkboxDetuneCents = cents;
    }

    if (parsed.options.containsKey ("--talkbox-chord"))
    {
        // 半音のコンマ区切り（1〜6個）。例: 0,4,7（長三和音）。
        juce::StringArray items;
        items.addTokens (parsed.options["--talkbox-chord"], ",", "");
        std::vector<float> chord;

        for (const auto& item : items)
        {
            double v = 0.0;

            if (! parseRange (item, -kMaxToolSemitones, kMaxToolSemitones, v))
            {
                printError ("--talkbox-chord must be 1 to 6 semitone offsets from -48 to 48 separated by commas (e.g. 0,4,7): " + parsed.options["--talkbox-chord"]);
                return 2;
            }

            chord.push_back ((float) v);
        }

        if (chord.empty() || chord.size() > 6)
        {
            printError ("--talkbox-chord must be 1 to 6 semitone offsets from -48 to 48 separated by commas (e.g. 0,4,7): " + parsed.options["--talkbox-chord"]);
            return 2;
        }

        settings.talkboxChord = chord;
    }

    // 固定フレーズ・キャリア（sequence）の項目。sequenceでは--talkbox-seqが必須で、seq・bpm・step・advance・glideはsequenceのときだけ意味を持つ。
    {
        double bpm = settings.talkboxBpm, step = settings.talkboxStepBeats, glide = settings.talkboxGlideMs;

        if (! readNumber ("--talkbox-bpm", 60.0, 200.0, bpm) || ! readNumber ("--talkbox-step", 0.0625, 4.0, step) || ! readNumber ("--talkbox-glide", 0.0, 500.0, glide))
            return 2;

        settings.talkboxBpm = (float) bpm;
        settings.talkboxStepBeats = (float) step;
        settings.talkboxGlideMs = (float) glide;

        if (parsed.options.containsKey ("--talkbox-advance"))
        {
            const auto v = parsed.options["--talkbox-advance"].toLowerCase();

            if (v != "free" && v != "syllable")
            {
                printError ("--talkbox-advance must be free or syllable");
                return 2;
            }

            settings.talkboxAdvance = v == "syllable" ? TalkboxAdvance::Syllable : TalkboxAdvance::Free;
        }

        bool sequenceOptionGiven = false;

        for (const char* k : { "--talkbox-seq", "--talkbox-bpm", "--talkbox-step", "--talkbox-advance", "--talkbox-glide" })
            sequenceOptionGiven = sequenceOptionGiven || parsed.options.containsKey (k);

        if (settings.talkboxCarrier != TalkboxCarrier::Sequence)
        {
            if (sequenceOptionGiven)
            {
                printError ("--talkbox-seq, --talkbox-bpm, --talkbox-step, --talkbox-advance and --talkbox-glide can be used with --talkbox-carrier sequence only");
                return 2;
            }
        }
        else
        {
            if (! parsed.options.containsKey ("--talkbox-seq"))
            {
                printError ("--talkbox-carrier sequence needs --talkbox-seq (e.g. G2,Bb2,D3,Bb2)");
                return 2;
            }

            if (! parseNoteSequence (parsed.options["--talkbox-seq"], settings.talkboxSeq))
            {
                printError ("--talkbox-seq must be 1 to 64 steps separated by commas, each 1 to 6 notes joined by '+' (note names like G2 Bb2 F#3 with C4 = 60, or MIDI numbers 24 to 96): "
                            + parsed.options["--talkbox-seq"]);
                return 2;
            }

            if (settings.talkboxAdvance == TalkboxAdvance::Syllable && (parsed.options.containsKey ("--talkbox-bpm") || parsed.options.containsKey ("--talkbox-step")))
            {
                printError ("--talkbox-bpm and --talkbox-step have no effect with --talkbox-advance syllable");
                return 2;
            }

            if (settings.talkboxAdvance == TalkboxAdvance::Free && settings.talkboxGlideMs > 1000.0f * 60.0f / settings.talkboxBpm * settings.talkboxStepBeats)
            {
                printError ("--talkbox-glide is longer than one step (60 / bpm * step seconds)");
                return 2;
            }
        }
    }

    // 上書き・実験用のキャリアは、ピッチの効果だけ（またはトークボックス）のプリセットでだけ意味を持つ。無視されて取り違えないよう、他は拒否する。
    // （ケロケロの効果はEffect::Noneだが補正量をEngineが計算するため、試聴用の経路では再現できない。プリセットのIDで判定する）
    const bool overridable = settings.preset == Preset::Normal || settings.preset == Preset::Helium || settings.preset == Preset::Minion || settings.preset == Preset::Giant
                             || settings.preset == Preset::Talkbox;

    if ((settings.semitonesOverride.has_value() || settings.formantOverride.has_value()) && ! overridable)
    {
        printError ("--semitones and --formant can be used with the normal, helium, minion, giant and talkbox presets only");
        return 2;
    }

    bool talkboxOptionGiven = false;

    for (const char* k : { "--talkbox-carrier", "--talkbox-hz", "--talkbox-chord", "--talkbox-voicing-floor", "--talkbox-scale", "--talkbox-key", "--talkbox-spread", "--talkbox-detune",
                           "--talkbox-octave-up", "--talkbox-bands", "--talkbox-high-hz", "--talkbox-air-db", "--talkbox-consonant", "--talkbox-seq", "--talkbox-bpm", "--talkbox-step",
                           "--talkbox-advance", "--talkbox-glide", "--talkbox-range" })
        talkboxOptionGiven = talkboxOptionGiven || parsed.options.containsKey (k);

    if (talkboxOptionGiven && settings.preset != Preset::Talkbox)
    {
        printError ("the --talkbox-* options can be used with --preset talkbox only");
        return 2;
    }

    // 音域は製品の固定フレーズのもの。実験用のキャリア（検出f0・固定・量子化・フレーズ）はキャリアの音程を自分で決めるため、音域を掛けない。取り違えないよう拒否する。
    if (parsed.options.containsKey ("--talkbox-range") && (usesVocoder (settings) || settings.semitonesOverride.has_value() || settings.formantOverride.has_value()))
    {
        printError ("--talkbox-range can be used with the product's talkbox only (not with the other --talkbox-* options, --semitones or --formant)");
        return 2;
    }

    if ((parsed.options.containsKey ("--talkbox-scale") || parsed.options.containsKey ("--talkbox-key") || parsed.options.containsKey ("--talkbox-spread")) && settings.talkboxCarrier != TalkboxCarrier::Quantized)
    {
        printError ("--talkbox-scale, --talkbox-key and --talkbox-spread can be used with --talkbox-carrier quantized only");
        return 2;
    }

    Audio in;

    if (! readWav (inFile, in, error))
    {
        std::fprintf (stderr, "%s\n", error.toRawUTF8());
        return 2;
    }

    const auto result = processAudio (in.samples, in.sampleRate, settings);

    const bool floatOut = parsed.options.containsKey ("--float");

    if (! writeWav (outFile, result.output, in.sampleRate, floatOut, error))
    {
        std::fprintf (stderr, "%s\n", error.toRawUTF8());
        return 2;
    }

    juce::String out;
    out << "in:  " << inFile.getFullPathName() << " (" << juce::String ((double) in.samples.size() / in.sampleRate, 2) << " s, "
        << juce::String (in.sampleRate, 0) << " Hz" << (in.numChannels > 1 ? ", channel 1 of " + juce::String (in.numChannels) : juce::String()) << ")\n";
    out << "out: " << outFile.getFullPathName() << (floatOut ? " (32-bit float, for --compare)" : " (16-bit PCM)") << "\n";
    out << "settings: noise reduction " << (settings.nrEnabled ? "ON" : "OFF") << ", background " << juce::String (settings.nrBackground, 2) << ", impact "
        << juce::String (settings.nrImpact, 2) << ", near "
        << (settings.nearThresholdDb > kNearThresholdDefaultDb ? juce::String (settings.nearThresholdDb, 0) + " dBFS" : juce::String ("OFF"))
        << ", EQ " << (settings.eqEnabled ? "ON" : "OFF");

    if (settings.eqEnabled)
        out << " output gain " << juce::String (settings.eqOutputGainDb, 1) << "dB";

    if (settings.eqEnabled)
        for (const auto& b : settings.eqBands)
            out << " [" << (b.on ? "" : "off ") << eqTypeId (b.type) << " " << juce::String (b.hz, 0) << "Hz " << juce::String (b.gainDb, 1) << "dB Q"
                << juce::String (b.q, 2) << "]";

    if (settings.deEssEnabled)
        out << ", de-esser ON " << juce::String (settings.deEssHz, 0) << "Hz max " << juce::String (settings.deEssMaxDb, 1) << "dB";
    else
        out << ", de-esser OFF";

    out << "\nengine: preset " << kPresets[(size_t) settings.preset].id << ", gain " << juce::String (settings.gainDb, 1) << " dB, layer1 pitch " << settings.pitch
        << ", reverb " << juce::String (settings.reverb, 2);

    if (settings.semitonesOverride.has_value() || settings.formantOverride.has_value())
        out << ", preset values overridden: semitones "
            << juce::String (settings.semitonesOverride.value_or (kPresets[(size_t) settings.preset].semitones), 2) << ", formant "
            << juce::String (settings.formantOverride.value_or (kPresets[(size_t) settings.preset].formant), 2);

    if (settings.preset == Preset::Talkbox && ! usesVocoder (settings))
        out << ", talkbox: product fixed phrase (range " << talkboxRangeId (settings.talkboxRange) << ")";

    if (settings.preset == Preset::Talkbox && usesVocoder (settings))
    {
        out << ", talkbox carrier "
            << (settings.talkboxCarrier == TalkboxCarrier::Fixed       ? "fixed " + juce::String (settings.talkboxFixedHz, 1) + " Hz"
                : settings.talkboxCarrier == TalkboxCarrier::Quantized ? "quantized f0 (" + juce::String (settings.talkboxScale == TalkboxScale::Major   ? "major"
                                                                                                          : settings.talkboxScale == TalkboxScale::Minor ? "minor"
                                                                                                                                                         : "chromatic")
                                                                             + ", key " + juce::String (settings.talkboxKey) + ", spread " + juce::String (settings.talkboxSpread, 2) + ")"
                : settings.talkboxCarrier == TalkboxCarrier::Sequence
                    ? "fixed phrase (" + juce::String ((int) settings.talkboxSeq.size()) + " steps, "
                          + (settings.talkboxAdvance == TalkboxAdvance::Syllable
                                 ? juce::String ("advance per syllable")
                                 : juce::String (settings.talkboxBpm, 1) + " bpm, " + juce::String (settings.talkboxStepBeats, 4) + " beat steps")
                          + ", glide " + juce::String (settings.talkboxGlideMs, 0) + " ms)"
                    : juce::String ("follow f0"))
            << " chord";

        for (const auto c : settings.talkboxChord)
            out << " " << juce::String (c, 1);

        out << ", voicing floor " << juce::String (settings.talkboxVoicingFloor, 2);

        if (usesVocoder (settings))
        {
            out << ", experimental vocoder: " << settings.talkboxBands << " bands up to " << juce::String (settings.talkboxHighHz, 0) << " Hz, air " << juce::String (settings.talkboxAirDb, 1)
                << " dB, consonant " << juce::String (settings.talkboxConsonant, 2) << ", detune cents";

            for (const auto c : settings.talkboxDetuneCents)
                out << " " << juce::String (c, 1);

            if (settings.talkboxOctaveUpDb.has_value())
                out << ", octave up " << juce::String (*settings.talkboxOctaveUpDb, 1) << " dB";
        }
    }

    if (settings.talkboxCarrier == TalkboxCarrier::Sequence && settings.talkboxAdvance == TalkboxAdvance::Syllable)
    {
        out << ", syllable onsets " << (int) result.sequenceOnsets.size() << " at s:";

        for (const auto o : result.sequenceOnsets)
            out << " " << juce::String ((double) o / in.sampleRate, 2);
    }

    out << ", block " << juce::String (result.blocks.empty() ? 0 : result.blocks.front().blockSamples) << " samples\n";
    out << "noise reduction latency: " << result.latencySamples << " samples (" << juce::String (1000.0 * result.latencySamples / in.sampleRate, 2)
        << " ms); removed from the output (the output is aligned with the input)\n";

    if (result.shifterLatencySamples > 0)
        out << "pitch shifter latency: " << result.shifterLatencySamples << " samples (" << juce::String (1000.0 * result.shifterLatencySamples / in.sampleRate, 2)
            << " ms); also removed from the output\n";

    out << "error flags: " << (int) result.errorFlags << ", output FIFO underflows: " << result.underflowCount << "\n";

    // 区間ごとのゲート・インパクト抑制の統計（入力の区間。区間ファイルがなければ入力を自動判定）。
    std::vector<Segment> segs;

    if (parsed.options.containsKey ("--segments"))
    {
        if (! loadSegmentsFile (parsed.options["--segments"], segs, error))
        {
            std::fprintf (stderr, "%s\n", error.toRawUTF8());
            return 2;
        }

        warnSegmentsBeyond (segs, (double) in.samples.size() / in.sampleRate, "--segments");
    }
    else
        segs = detectSegments (in.samples, in.sampleRate);

    if (settings.nrEnabled && ! segs.empty())
    {
        out << "\ngate / impact statistics per segment (output-time samples, aligned to the input timeline)\n";
        out << " #  time(s)       kind             gate open [%]  impact attenuation active [%]\n";

        for (size_t i = 0; i < segs.size(); ++i)
        {
            long total = 0, closed = 0, impact = 0;

            for (const auto& b : result.blocks)
            {
                const double mid = b.startSec + 0.5 * (double) b.blockSamples / in.sampleRate;

                if (mid >= segs[i].startSec && mid < segs[i].endSec)
                {
                    total += b.blockSamples;
                    closed += b.gateClosedSamples;
                    impact += b.impactSamples;
                }
            }

            out << juce::String ((int) i + 1).paddedLeft (' ', 2) << "  " << timeRange (segs[i]) << " " << juce::String (segKindId (segs[i].kind)).paddedRight (' ', 15)
                << (total > 0 ? juce::String (100.0 * (double) (total - closed) / (double) total, 1).paddedLeft (' ', 10) : juce::String ("n/a").paddedLeft (' ', 10))
                << (total > 0 ? juce::String (100.0 * (double) impact / (double) total, 1).paddedLeft (' ', 20) : juce::String ("n/a").paddedLeft (' ', 20)) << "\n";
        }
    }

    if (parsed.options.containsKey ("--trace"))
    {
        juce::String csv ("time_s,input_rms_dbfs,output_rms_dbfs,gate_open_fraction,impact_attenuated_fraction\n");

        for (const auto& b : result.blocks)
        {
            const long a = (long) std::lround (b.startSec * in.sampleRate);

            if (a + b.blockSamples <= 0 || a >= (long) in.samples.size())
                continue;

            csv << juce::String (b.startSec, 3) << "," << juce::String (rmsOf (in.samples, a, a + b.blockSamples), 1) << ","
                << juce::String (rmsOf (result.output, a, a + b.blockSamples), 1) << "," << juce::String (1.0 - (double) b.gateClosedSamples / b.blockSamples, 3) << ","
                << juce::String ((double) b.impactSamples / b.blockSamples, 3) << "\n";
        }

        if (! cwd.getChildFile (parsed.options["--trace"]).replaceWithText (csv))
        {
            std::fprintf (stderr, "cannot write trace: %s\n", parsed.options["--trace"].toRawUTF8());
            return 2;
        }
    }

    print (out);
    return 0;
}

int runCompare (const juce::StringArray& args)
{
    const auto parsed = parseArgs (args, { "--segments", "--sonar-segments" });
    const char* usage = "usage: VoiceChangeTests --compare <raw.wav> <sonar.wav> <ours.wav> [--segments <file>] [--sonar-segments <file>]\n";

    if (! parsed.error.isEmpty() || parsed.positional.size() != 3)
    {
        printError (parsed.error, usage);
        return 2;
    }

    const auto cwd = juce::File::getCurrentWorkingDirectory();
    std::array<Audio, 3> audio;
    juce::String error;

    for (int i = 0; i < 3; ++i)
        if (! readWav (cwd.getChildFile (parsed.positional[i]), audio[(size_t) i], error))
        {
            std::fprintf (stderr, "%s\n", error.toRawUTF8());
            return 2;
        }

    if (! juce::approximatelyEqual (audio[1].sampleRate, audio[0].sampleRate) || ! juce::approximatelyEqual (audio[2].sampleRate, audio[0].sampleRate))
    {
        std::fprintf (stderr, "sample rates differ (%.0f / %.0f / %.0f Hz); convert them to the same rate first\n", audio[0].sampleRate, audio[1].sampleRate,
                      audio[2].sampleRate);
        return 2;
    }

    std::vector<Segment> segs;

    if (parsed.options.containsKey ("--segments") && ! loadSegmentsFile (parsed.options["--segments"], segs, error))
    {
        std::fprintf (stderr, "%s\n", error.toRawUTF8());
        return 2;
    }

    warnSegmentsBeyond (segs, (double) audio[0].samples.size() / audio[0].sampleRate, "--segments");

    std::vector<Segment> sonarSegs;

    if (parsed.options.containsKey ("--sonar-segments") && ! loadSegmentsFile (parsed.options["--sonar-segments"], sonarSegs, error))
    {
        std::fprintf (stderr, "%s\n", error.toRawUTF8());
        return 2;
    }

    warnSegmentsBeyond (sonarSegs, (double) audio[1].samples.size() / audio[1].sampleRate, "--sonar-segments");

    const auto result = compareRecordings (audio[0].samples, audio[1].samples, audio[2].samples, audio[0].sampleRate,
                                           parsed.options.containsKey ("--segments") ? &segs : nullptr,
                                           parsed.options.containsKey ("--sonar-segments") ? &sonarSegs : nullptr);
    print (formatReport (result));
    return 0;
}

} // namespace vc::rectool
