#include "ps2_audio_stream.h"

#include "ps2_host_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern std::atomic<uint32_t> g_fnr3Hits; // FNR3-HIT: loud moments so far, counted by the sound chip (iop_spu2.cpp)
namespace
{
    std::atomic<uint32_t> g_allRepeats{0u};
    // FNR3-AUDIO: what the queue between the game and the loudspeaker did, for the 5-second line of PS2X_AUDIO_LOG=1.
    std::atomic<uint32_t> g_logQueueMin{0xFFFFFFFFu}, g_logQueueMax{0u}, g_logSlow{0u}, g_logFast{0u}, g_logCalls{0u};
    std::atomic<uint64_t> g_logQueueSum{0u};
}

Spu2FrameRing::Spu2FrameRing(size_t capacityFrames, size_t prebufferFrames, size_t maxLatencyFrames, size_t targetLatencyFrames)
    : m_samples((capacityFrames + 1u) * 2u),
      m_capacity(capacityFrames + 1u),
      m_prebuffer(std::min(prebufferFrames, capacityFrames)),
      m_maxLatency(std::min(maxLatencyFrames, capacityFrames)),
      m_targetLatency(std::min(targetLatencyFrames, capacityFrames))
{
}

size_t Spu2FrameRing::available() const noexcept
{
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    return (write + m_capacity - read) % m_capacity;
}

size_t Spu2FrameRing::push(const int16_t *samples, size_t frames)
{
    const size_t write = m_writeIndex.load(std::memory_order_relaxed);
    const size_t read = m_readIndex.load(std::memory_order_acquire);
    const size_t free = m_capacity - 1u - (write + m_capacity - read) % m_capacity;
    const size_t count = std::min(frames, free);
    for (size_t i = 0; i < count;)
    {
        const size_t index = (write + i) % m_capacity;
        const size_t run = std::min(count - i, m_capacity - index);
        std::memcpy(&m_samples[index * 2u], samples + i * 2u, run * 2u * sizeof(int16_t));
        i += run;
    }
    m_writeIndex.store((write + count) % m_capacity, std::memory_order_release);
    return count;
}

// FNR3-AUDIO: what the queue does when the game is slower or faster than real time.
//
// The game hands its sound over in pieces (one per picture). At full speed the queue stays near its target and the sound
// is played as it is. When the game falls behind (a loading screen, a heavy picture) the sound used to run dry: a hole, or
// before that a lower, wavering tone. Now the sound is STRETCHED instead: a short piece (5-35 ms) that was just played is
// played once more, joined at the place where the two waves look most alike and blended over, so the tone stays right and
// nothing is missing. If the queue gets too long, a piece is left out the same way. Only when the game stands still for
// longer than the queue plus kMaxInvented does the sound fade out.
namespace
{
    constexpr size_t kCross = 384u;          // blending, 8 ms
    constexpr size_t kLagMin = 240u;         // shortest piece, 5 ms
    constexpr size_t kLagMax = 1680u;        // longest piece, 35 ms
    constexpr size_t kLow = 2160u;           // below 45 ms: play a piece twice
    constexpr size_t kHigh = 7920u;          // above 165 ms: leave a piece out
    constexpr size_t kMaxInvented = 4800u;   // at most 100 ms of repeats without anything new from the game
    constexpr size_t kRestart = 1200u;       // after a hole, start again with 25 ms
    constexpr uint32_t kFade = 240u;         // 5 ms

    struct Stretch // only the loudspeaker's thread comes here, and there is one queue
    {
        double level = -1.0;    // the queue's length, smoothed
        uint32_t fadeIn = 0u;   // frames of the soft start still to go
        uint32_t fadeLong = kFade; // out of these
        size_t cross = 0u;      // frames of the blend still to go
        ptrdiff_t from = 0;     // where the old wave is, seen from the new one
        size_t invented = 0u;   // repeats since the game last kept up
        size_t lastWrite = 0u;
        bool everPlayed = false;
        double rate = 1.0;      // how much the game delivers, 1 = real time, over the last third of a second
        size_t sinceHole = 1u << 30; // frames
        bool resting = false;   // loading: wait until the game keeps up again
    };
    Stretch g_stretch;
    std::atomic<uint32_t> g_logRepeats{0u}, g_logSkips{0u};
}

size_t Spu2FrameRing::pop(int16_t *out, size_t frames)
{
    Stretch &st = g_stretch;
    size_t read = m_readIndex.load(std::memory_order_relaxed);
    const size_t write = m_writeIndex.load(std::memory_order_acquire);
    size_t queued = (write + m_capacity - read) % m_capacity;

    const size_t fresh = (write + m_capacity - st.lastWrite) % m_capacity;
    st.lastWrite = write;
    st.invented -= std::min(st.invented, fresh);

    st.rate += (static_cast<double>(fresh) / static_cast<double>(frames) - st.rate) * std::min(1.0, static_cast<double>(frames) / 16000.0);
    st.sinceHole += frames;

    // While a fight loads the game stands still again and again: scraps of sound with holes between them. One quiet moment
    // is better, so after the second hole within a second the sound waits until the game keeps up again.
    if (m_starving && st.resting)
    {
        if (st.rate < 0.8 || queued < m_prebuffer)
        {
            const size_t most = std::max(m_prebuffer * 2u, m_targetLatency); // what waits must not grow old
            if (queued > most)
                m_readIndex.store((read + queued - most) % m_capacity, std::memory_order_release);
            std::memset(out, 0, frames * 2u * sizeof(int16_t));
            return 0u;
        }
        st.resting = false;
        st.fadeIn = 9600u; // comes back over a fifth of a second
    }
    if (m_starving && queued < (st.everPlayed ? std::min(m_prebuffer, kRestart) : m_prebuffer))
    {
        std::memset(out, 0, frames * 2u * sizeof(int16_t));
        return 0u;
    }
    if (m_starving)
    {
        st.level = static_cast<double>(queued);
        st.fadeLong = st.fadeIn = st.fadeIn > kFade ? st.fadeIn : kFade;
        st.cross = 0u;
        st.everPlayed = true;
    }
    m_starving = false;

    if (queued > m_maxLatency)
    {
        m_latencyDroppedFrames.fetch_add(queued - m_maxLatency, std::memory_order_relaxed);
        read = (read + queued - m_maxLatency) % m_capacity;
        queued = m_maxLatency;
        st.fadeLong = st.fadeIn = kFade;
        st.cross = 0u;
    }

    // The two clocks (the game's and the loudspeaker's) never agree exactly: up to 1% of speed, changed slowly, is not heard.
    double ratio = 1.0;
    if (m_targetLatency != 0u)
    {
        st.level += (static_cast<double>(queued) - st.level) * 0.03;
        const double target = static_cast<double>(m_targetLatency);
        ratio = 1.0 + std::clamp((st.level - target) / target * 0.05, -0.01, 0.01);
    }

    {
        const uint32_t q = static_cast<uint32_t>(queued);
        if (q < g_logQueueMin.load(std::memory_order_relaxed))
            g_logQueueMin.store(q, std::memory_order_relaxed);
        if (q > g_logQueueMax.load(std::memory_order_relaxed))
            g_logQueueMax.store(q, std::memory_order_relaxed);
        g_logQueueSum.fetch_add(q, std::memory_order_relaxed);
        g_logCalls.fetch_add(1u, std::memory_order_relaxed);
        if (ratio < 0.995)
            g_logSlow.fetch_add(1u, std::memory_order_relaxed);
        else if (ratio > 1.005)
            g_logFast.fetch_add(1u, std::memory_order_relaxed);
    }

    const auto mono = [&](size_t at) -> float
    {
        const size_t i = (at % m_capacity) * 2u;
        return static_cast<float>(m_samples[i]) + static_cast<float>(m_samples[i + 1u]);
    };
    // The best place to join: the piece of kCross frames at `here` against the ones `sign` * lag away.
    const auto bestLag = [&](size_t here, int sign, size_t most) -> size_t
    {
        constexpr size_t kStep = 6u;
        float want[kCross / kStep];
        float wantPower = 1.0f;
        for (size_t i = 0; i < kCross / kStep; ++i)
        {
            want[i] = mono(here + i * kStep);
            wantPower += want[i] * want[i];
        }
        const auto score = [&](size_t lag)
        {
            const size_t there = sign < 0 ? here + m_capacity - lag : here + lag;
            float dot = 0.0f, power = 1.0f;
            for (size_t i = 0; i < kCross / kStep; ++i)
            {
                const float v = mono(there + i * kStep);
                dot += v * want[i];
                power += v * v;
            }
            // Alike in shape and in loudness; between equals the longer piece (fewer joins).
            return 2.0f * dot / (wantPower + power) + 0.10f * static_cast<float>(lag) / static_cast<float>(kLagMax);
        };
        size_t best = most;
        float bestScore = -1e9f;
        for (size_t lag = kLagMin; lag <= most; lag += 4u)
        {
            const float v = score(lag);
            if (v > bestScore)
            {
                bestScore = v;
                best = lag;
            }
        }
        const size_t middle = best;
        for (size_t lag = std::max(kLagMin, middle - 3u); lag <= std::min(most, middle + 3u); ++lag)
        {
            const float v = score(lag);
            if (v > bestScore)
            {
                bestScore = v;
                best = lag;
            }
        }
        return best;
    };

    size_t produced = 0u;
    size_t position = read; // whole frames; m_phase is the part between two frames
    size_t left = queued;   // frames from `position` to the end of the queue
    double phase = m_phase;
    while (produced < frames)
    {
        if (m_targetLatency != 0u && st.cross == 0u && produced % 32u == 0u)
        {
            if (left < kLow && left > kCross + 8u && st.invented < kMaxInvented)
            {
                const size_t lag = bestLag(position, -1, kLagMax);
                position = (position + m_capacity - lag) % m_capacity;
                left += lag;
                st.invented += lag;
                st.from = static_cast<ptrdiff_t>(lag);
                st.cross = kCross;
                g_logRepeats.fetch_add(1u, std::memory_order_relaxed);
                g_allRepeats.fetch_add(1u, std::memory_order_relaxed);
            }
            else if (left > kHigh)
            {
                const size_t lag = bestLag(position, 1, kLagMax);
                position = (position + lag) % m_capacity;
                left -= lag;
                st.from = -static_cast<ptrdiff_t>(lag);
                st.cross = kCross;
                g_logSkips.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (left < 2u)
            break;
        const auto sample = [&](size_t at, size_t channel) -> double
        {
            const double s0 = m_samples[(at % m_capacity) * 2u + channel];
            const double s1 = m_samples[((at + 1u) % m_capacity) * 2u + channel];
            return s0 + (s1 - s0) * phase;
        };
        for (size_t channel = 0; channel < 2u; ++channel)
        {
            double v = sample(position, channel);
            if (st.cross != 0u)
            {
                const double w = static_cast<double>(st.cross) / static_cast<double>(kCross);
                v = v * (1.0 - w) + sample(static_cast<size_t>(static_cast<ptrdiff_t>(position + m_capacity) + st.from), channel) * w;
            }
            out[produced * 2u + channel] = static_cast<int16_t>(std::lrint(std::clamp(v, -32768.0, 32767.0)));
        }
        if (st.cross != 0u)
            --st.cross;
        ++produced;
        phase += ratio;
        const size_t step = static_cast<size_t>(phase);
        phase -= static_cast<double>(step);
        position = (position + step) % m_capacity;
        left -= std::min(left, step);
    }
    m_phase = phase;
    m_readIndex.store(position, std::memory_order_release);

    // A soft start after silence or a jump, and a soft end before a hole: no clicks at their edges.
    for (size_t i = 0; i < produced && st.fadeIn != 0u; ++i, --st.fadeIn)
    {
        const int32_t gain = static_cast<int32_t>((st.fadeLong - st.fadeIn) * 1024u / st.fadeLong);
        out[i * 2u] = static_cast<int16_t>(out[i * 2u] * gain / 1024);
        out[i * 2u + 1u] = static_cast<int16_t>(out[i * 2u + 1u] * gain / 1024);
    }
    if (produced < frames)
    {
        const size_t tail = std::min<size_t>(produced, kFade);
        for (size_t i = 0; i < tail; ++i)
        {
            const size_t at = produced - tail + i;
            const int32_t gain = static_cast<int32_t>(tail - i);
            out[at * 2u] = static_cast<int16_t>(out[at * 2u] * gain / static_cast<int32_t>(tail));
            out[at * 2u + 1u] = static_cast<int16_t>(out[at * 2u + 1u] * gain / static_cast<int32_t>(tail));
        }
        std::memset(out + produced * 2u, 0, (frames - produced) * 2u * sizeof(int16_t));
        m_starving = true;
        m_phase = 0.0;
        st.cross = 0u;
        st.fadeIn = 0u;
        st.resting = st.sinceHole < 48000u;
        st.sinceHole = 0u;
        m_underruns.fetch_add(1u, std::memory_order_relaxed);
    }
    return produced;
}

namespace
{
    constexpr unsigned int kSpu2SampleRate = 48000u;
    // 250 ms of headroom, 40 ms to (re)start, playback rate held around 100 ms of queue, and never more
    // than 200 ms behind the game. A 5% rate swing covers the few percent the IOP's emulated 48 kHz
    // drifts from the device (fast at the title, slow when the EE misses vblanks) without cutting audio.
    constexpr size_t kRingFrames = kSpu2SampleRate / 4u;
    constexpr size_t kPrebufferFrames = kSpu2SampleRate / 25u;
    constexpr size_t kTargetLatencyFrames = kSpu2SampleRate / 10u;
    constexpr size_t kMaxLatencyFrames = kSpu2SampleRate / 5u;

    // raylib audio callbacks carry no user pointer.
    std::atomic<Spu2FrameRing *> g_activeRing{nullptr};

#if !defined(PLATFORM_VITA)
    void fillHostAudio(void *buffer, unsigned int frames)
    {
        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
        if (!ring)
        {
            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
            return;
        }
        ring->pop(static_cast<int16_t *>(buffer), frames);

        // FNR3-AUDIO: PS2X_AUDIO_OUT=<file.raw> keeps what really goes to the loudspeaker (16 bit, stereo, 48000),
        // PS2X_AUDIO_LOG=1 says every 5 seconds how full the queue was and how often the playing speed was bent.
        static std::FILE *const s_out = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_AUDIO_OUT");
            return path && *path ? std::fopen(path, "wb") : nullptr;
        }();
        if (s_out)
            std::fwrite(buffer, 4u, frames, s_out);
        static const bool s_log = []() { const char *e = std::getenv("PS2X_AUDIO_LOG"); return e && e[0] == '1'; }();
        static uint64_t s_frames = 0u, s_last = 0u;
        s_frames += frames;
        if (s_log && s_frames - s_last >= 5u * kSpu2SampleRate)
        {
            s_last = s_frames;
            const uint32_t calls = std::max(1u, g_logCalls.exchange(0u));
            std::fprintf(stderr, "[fnr3:audio] queue %.0f..%.0f ms (mean %.0f), callback %u frames, speed changed by more than 0.5%%: slower %u%% faster %u%% of the time, pieces repeated %u left out %u, gaps so far %llu\n",
                         g_logQueueMin.exchange(0xFFFFFFFFu) / 48.0, g_logQueueMax.exchange(0u) / 48.0, g_logQueueSum.exchange(0u) / 48.0 / calls, frames,
                         g_logSlow.exchange(0u) * 100u / calls, g_logFast.exchange(0u) * 100u / calls, g_logRepeats.exchange(0u), g_logSkips.exchange(0u), static_cast<unsigned long long>(ring->underruns()));
            if (s_out)
                std::fflush(s_out);
        }
    }
#endif
}

namespace
{
    std::atomic<uint64_t> g_pushedFrames{0};
}

uint64_t spu2AudioPushedFrames()
{
    return g_pushedFrames.load(std::memory_order_relaxed);
}

uint64_t spu2AudioUnderruns()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->underruns() : 0u;
}

uint64_t spu2AudioLatencyDroppedFrames()
{
    const Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);
    return ring ? ring->latencyDroppedFrames() : 0u;
}

struct Spu2AudioOutput::Impl
{
    Spu2FrameRing ring{kRingFrames, kPrebufferFrames, kMaxLatencyFrames, kTargetLatencyFrames};
    bool started = false;
    bool unavailable = false;
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
#endif

    void start()
    {
#if defined(PLATFORM_VITA)
        unavailable = true;
#else
        // The device is opened with the window; until then audio is dropped, like on a muted TV.
        if (!IsAudioDeviceReady())
            return;
        stream = LoadAudioStream(kSpu2SampleRate, 16u, 2u);
        if (!IsAudioStreamValid(stream))
        {
            unavailable = true;
            return;
        }
        g_activeRing.store(&ring, std::memory_order_release);
        SetAudioStreamCallback(stream, &fillHostAudio);
        PlayAudioStream(stream);
        started = true;
#endif
    }

    ~Impl()
    {
#if !defined(PLATFORM_VITA)
        if (started)
        {
            StopAudioStream(stream);
            g_activeRing.store(nullptr, std::memory_order_release);
            UnloadAudioStream(stream);
        }
#endif
    }
};

Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())
{
}

Spu2AudioOutput::~Spu2AudioOutput() = default;

namespace
{
    // PS2X_AUDIO_CAPTURE=<file.wav> records the SPU2 mix as the runtime produces it, independent
    // of the host device, so audio regressions can be compared offline.
    class Spu2WavCapture
    {
    public:
        Spu2WavCapture()
        {
            const char *path = std::getenv("PS2X_AUDIO_CAPTURE");
            if (!path || !*path)
                return;
            m_file = std::fopen(path, "wb");
            if (!m_file)
            {
                std::fprintf(stderr, "[audio] PS2X_AUDIO_CAPTURE: cannot open '%s' for writing\n", path);
                return;
            }
            writeHeader();
        }

        ~Spu2WavCapture()
        {
            if (m_file)
                std::fclose(m_file);
        }

        void append(const int16_t *samples, size_t frames)
        {
            if (!m_file || frames == 0u)
                return;
            std::fwrite(samples, sizeof(int16_t) * 2u, frames, m_file);
            m_dataBytes += static_cast<uint32_t>(frames * sizeof(int16_t) * 2u);
            // Keep the header valid so a killed process still leaves a playable file.
            writeHeader();
            std::fseek(m_file, 0, SEEK_END);
        }

    private:
        static void put32(uint8_t *p, uint32_t v)
        {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8u);
            p[2] = static_cast<uint8_t>(v >> 16u);
            p[3] = static_cast<uint8_t>(v >> 24u);
        }

        void writeHeader()
        {
            uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                             16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                             'd', 'a', 't', 'a', 0, 0, 0, 0};
            put32(h + 4, 36u + m_dataBytes);
            put32(h + 24, kSpu2SampleRate);
            put32(h + 28, kSpu2SampleRate * 4u);
            put32(h + 40, m_dataBytes);
            std::fseek(m_file, 0, SEEK_SET);
            std::fwrite(h, 1, sizeof(h), m_file);
        }

        std::FILE *m_file = nullptr;
        uint32_t m_dataBytes = 0u;
    };
}

void Spu2AudioOutput::submit(const int16_t *samples, size_t frames)
{
    static Spu2WavCapture capture;
    capture.append(samples, frames);
    if (!m_impl->started && !m_impl->unavailable)
        m_impl->start();
    if (m_impl->started)
    {
        g_pushedFrames.fetch_add(frames, std::memory_order_relaxed);
        // FNR3-HIT: did the game stand still for a moment around a loud hit? (PS2X_AUDIO_LOG=1)
        static const bool s_log = []() { const char *e = std::getenv("PS2X_AUDIO_LOG"); return e && e[0] == '1'; }();
        if (s_log)
        {
            using Clock = std::chrono::steady_clock;
            struct Push { Clock::time_point when; float wait; float queue; };
            static Push s_ring[256] = {};
            static uint32_t s_count = 0u, s_hits = 0u, s_repeats = 0u, s_repeatsAtHit = 0u;
            static Clock::time_point s_last = Clock::now(), s_hitAt{};
            static bool s_open = false;
            const Clock::time_point now = Clock::now();
            const float wait = std::chrono::duration<float, std::milli>(now - s_last).count();
            s_last = now;
            s_ring[s_count++ % 256u] = {now, wait, static_cast<float>(m_impl->ring.available()) / 48.0f};
            const uint32_t hits = g_fnr3Hits.load(std::memory_order_relaxed);
            if (!s_open && hits != s_hits)
            {
                s_open = true;
                s_hitAt = now;
                s_repeatsAtHit = g_allRepeats.load(std::memory_order_relaxed);
            }
            s_hits = hits;
            (void)s_repeats;
            if (s_open && now - s_hitAt > std::chrono::milliseconds(1000))
            {
                s_open = false;
                float before = 0.0f, after = 0.0f, low = 1000.0f;
                for (const Push &p : s_ring)
                {
                    const float at = std::chrono::duration<float, std::milli>(p.when - s_hitAt).count();
                    if (at > -1000.0f && at <= 0.0f)
                        before = std::max(before, p.wait);
                    else if (at > 0.0f)
                    {
                        after = std::max(after, p.wait);
                        low = std::min(low, p.queue);
                    }
                }
                std::fprintf(stderr, "[fnr3:hit] game: longest wait between two pieces of sound %.0f ms in the second before, %.0f ms in the second after; queue low %.0f ms, patched %u times\n",
                             before, after, low, g_allRepeats.load(std::memory_order_relaxed) - s_repeatsAtHit);
            }
        }
        m_impl->ring.push(samples, frames);
    }
}
