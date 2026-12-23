#pragma once
// FNR3-MPEG2: a small MPEG-2 video decoder for the game's own films (phones have no FFmpeg here).
// The films are progressive 4:2:0 frame pictures with frame prediction only, and that is what it handles: anything else
// (field pictures, interlaced prediction, 4:2:2) makes feed() return false. Tables: ISO/IEC 13818-2, annex B.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace fnr3mpeg2
{
    inline constexpr uint8_t kIntraMatrix[64] = {
        8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37,
        19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
        22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
        26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
    };
    inline constexpr uint16_t kDcLuma[24] = {
        4, 3, 0, 2, 1, 2, 5, 3, 6, 3, 14, 4, 30, 5, 62, 6,
        126, 7, 254, 8, 510, 9, 511, 9,
    };
    inline constexpr uint16_t kDcChroma[24] = {
        0, 2, 1, 2, 2, 2, 6, 3, 14, 4, 30, 5, 62, 6, 126, 7,
        254, 8, 510, 9, 1022, 10, 1023, 10,
    };
    inline constexpr uint16_t kCoef0[226] = {
        3, 2, 4, 4, 5, 5, 6, 7, 38, 8, 33, 8, 10, 10, 29, 12,
        24, 12, 19, 12, 16, 12, 26, 13, 25, 13, 24, 13, 23, 13, 31, 14,
        30, 14, 29, 14, 28, 14, 27, 14, 26, 14, 25, 14, 24, 14, 23, 14,
        22, 14, 21, 14, 20, 14, 19, 14, 18, 14, 17, 14, 16, 14, 24, 15,
        23, 15, 22, 15, 21, 15, 20, 15, 19, 15, 18, 15, 17, 15, 16, 15,
        3, 3, 6, 6, 37, 8, 12, 10, 27, 12, 22, 13, 21, 13, 31, 15,
        30, 15, 29, 15, 28, 15, 27, 15, 26, 15, 25, 15, 19, 16, 18, 16,
        17, 16, 16, 16, 5, 4, 4, 7, 11, 10, 20, 12, 20, 13, 7, 5,
        36, 8, 28, 12, 19, 13, 6, 5, 15, 10, 18, 12, 7, 6, 9, 10,
        18, 13, 5, 6, 30, 12, 20, 16, 4, 6, 21, 12, 7, 7, 17, 12,
        5, 7, 17, 13, 39, 8, 16, 13, 35, 8, 26, 16, 34, 8, 25, 16,
        32, 8, 24, 16, 14, 10, 23, 16, 13, 10, 22, 16, 8, 10, 21, 16,
        31, 12, 26, 12, 25, 12, 23, 12, 22, 12, 31, 13, 30, 13, 29, 13,
        28, 13, 27, 13, 31, 16, 30, 16, 29, 16, 28, 16, 27, 16, 1, 6,
        2, 2,
    };
    inline constexpr uint16_t kCoef1[226] = {
        2, 2, 6, 3, 7, 4, 28, 5, 29, 5, 5, 6, 4, 6, 123, 7,
        124, 7, 35, 8, 34, 8, 250, 8, 251, 8, 254, 8, 255, 8, 31, 14,
        30, 14, 29, 14, 28, 14, 27, 14, 26, 14, 25, 14, 24, 14, 23, 14,
        22, 14, 21, 14, 20, 14, 19, 14, 18, 14, 17, 14, 16, 14, 24, 15,
        23, 15, 22, 15, 21, 15, 20, 15, 19, 15, 18, 15, 17, 15, 16, 15,
        2, 3, 6, 5, 121, 7, 39, 8, 32, 8, 22, 13, 21, 13, 31, 15,
        30, 15, 29, 15, 28, 15, 27, 15, 26, 15, 25, 15, 19, 16, 18, 16,
        17, 16, 16, 16, 5, 5, 7, 7, 252, 8, 12, 10, 20, 13, 7, 5,
        38, 8, 28, 12, 19, 13, 6, 6, 253, 8, 18, 12, 7, 6, 4, 9,
        18, 13, 6, 7, 30, 12, 20, 16, 4, 7, 21, 12, 5, 7, 17, 12,
        120, 7, 17, 13, 122, 7, 16, 13, 33, 8, 26, 16, 37, 8, 25, 16,
        36, 8, 24, 16, 5, 9, 23, 16, 7, 9, 22, 16, 13, 10, 21, 16,
        31, 12, 26, 12, 25, 12, 23, 12, 22, 12, 31, 13, 30, 13, 29, 13,
        28, 13, 27, 13, 31, 16, 30, 16, 29, 16, 28, 16, 27, 16, 1, 6,
        6, 4,
    };
    inline constexpr uint8_t kLevel[111] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
        33, 34, 35, 36, 37, 38, 39, 40, 1, 2, 3, 4, 5, 6, 7, 8,
        9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 1, 2, 3, 4, 5, 1,
        2, 3, 4, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 1, 2,
        1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2,
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    };
    inline constexpr uint8_t kRun[111] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3,
        3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 8, 8,
        9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    };
    inline constexpr uint8_t kAddress[72] = {
        1, 1, 3, 3, 2, 3, 3, 4, 2, 4, 3, 5, 2, 5, 7, 7,
        6, 7, 11, 8, 10, 8, 9, 8, 8, 8, 7, 8, 6, 8, 23, 10,
        22, 10, 21, 10, 20, 10, 19, 10, 18, 10, 35, 11, 34, 11, 33, 11,
        32, 11, 31, 11, 30, 11, 29, 11, 28, 11, 27, 11, 26, 11, 25, 11,
        24, 11, 8, 11, 15, 11, 0, 8,
    };
    inline constexpr uint8_t kPattern[128] = {
        1, 9, 11, 5, 9, 5, 13, 6, 13, 4, 23, 7, 19, 7, 31, 8,
        12, 4, 22, 7, 18, 7, 30, 8, 19, 5, 27, 8, 23, 8, 19, 8,
        11, 4, 21, 7, 17, 7, 29, 8, 17, 5, 25, 8, 21, 8, 17, 8,
        15, 6, 15, 8, 13, 8, 3, 9, 15, 5, 11, 8, 7, 8, 7, 9,
        10, 4, 20, 7, 16, 7, 28, 8, 14, 6, 14, 8, 12, 8, 2, 9,
        16, 5, 24, 8, 20, 8, 16, 8, 14, 5, 10, 8, 6, 8, 6, 9,
        18, 5, 26, 8, 22, 8, 18, 8, 13, 5, 9, 8, 5, 8, 5, 9,
        12, 5, 8, 8, 4, 8, 4, 9, 7, 3, 10, 5, 8, 5, 12, 6,
    };
    inline constexpr uint8_t kMotion[34] = {
        1, 1, 1, 2, 1, 3, 1, 4, 3, 6, 5, 7, 4, 7, 3, 7,
        11, 9, 10, 9, 9, 9, 17, 10, 16, 10, 15, 10, 14, 10, 13, 10,
        12, 10,
    };
    inline constexpr uint8_t kNonLinear[32] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22,
        24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112,
    };
    inline constexpr uint8_t kZigzag[2][64] = {
        {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
         35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63},
        {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
         51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63}};

    // Codes looked up by the next 16 bits (coefficients) or fewer.
    struct Code
    {
        uint8_t length = 0, run = 0, level = 0; // length 0: no such code. run 64: end of block, 65: escape
    };
    struct Tables
    {
        std::array<std::array<Code, 65536>, 2> coef;
        std::array<Code, 2048> address, dcLuma, dcChroma, motion;
        std::array<Code, 512> pattern;
        template <size_t N>
        static void put(std::array<Code, N> &t, int bits, uint32_t code, int length, uint8_t run, uint8_t level)
        {
            if (length <= 0 || length > bits)
                return;
            const uint32_t first = code << (bits - length), count = 1u << (bits - length);
            for (uint32_t i = 0; i < count && first + i < N; ++i)
                t[first + i] = {static_cast<uint8_t>(length), run, level};
        }
        Tables()
        {
            const uint16_t *source[2] = {kCoef0, kCoef1};
            for (int k = 0; k < 2; ++k)
            {
                for (int i = 0; i < 111; ++i)
                    put(coef[k], 16, source[k][i * 2], source[k][i * 2 + 1], kRun[i], kLevel[i]);
                put(coef[k], 16, source[k][222], source[k][223], 65, 0);
                put(coef[k], 16, source[k][224], source[k][225], 64, 0);
            }
            for (int i = 0; i < 33; ++i)
                put(address, 11, kAddress[i * 2], kAddress[i * 2 + 1], 0, static_cast<uint8_t>(i + 1));
            put(address, 11, kAddress[66], kAddress[67], 1, 0); // 33 more
            put(address, 11, kAddress[68], kAddress[69], 2, 0); // stuffing
            for (int i = 0; i < 64; ++i)
                put(pattern, 9, kPattern[i * 2], kPattern[i * 2 + 1], 0, static_cast<uint8_t>(i));
            for (int i = 0; i < 17; ++i)
                put(motion, 11, kMotion[i * 2], kMotion[i * 2 + 1], 0, static_cast<uint8_t>(i));
            for (int i = 0; i < 12; ++i)
            {
                put(dcLuma, 11, kDcLuma[i * 2], kDcLuma[i * 2 + 1], 0, static_cast<uint8_t>(i));
                put(dcChroma, 11, kDcChroma[i * 2], kDcChroma[i * 2 + 1], 0, static_cast<uint8_t>(i));
            }
        }
    };
    inline const Tables &tables()
    {
        static const std::unique_ptr<const Tables> t = std::make_unique<Tables>();
        return *t;
    }

    class Bits
    {
    public:
        Bits(const uint8_t *data, size_t size) : m_data(data), m_size(size) {}
        uint32_t peek(int n) const // n <= 25; zeros after the end
        {
            const size_t byte = m_at >> 3;
            uint32_t v = 0;
            for (size_t i = 0; i < 4u; ++i)
                v = v << 8 | (byte + i < m_size ? m_data[byte + i] : 0u);
            return v << (m_at & 7u) >> (32 - n);
        }
        void skip(int n) { m_at += static_cast<size_t>(n); }
        uint32_t get(int n)
        {
            if (n == 0)
                return 0u;
            const uint32_t v = peek(n);
            skip(n);
            return v;
        }
        bool over() const { return m_at > m_size * 8u; }

    private:
        const uint8_t *m_data;
        size_t m_size, m_at = 0;
    };

    struct Picture
    {
        std::vector<uint8_t> plane[3];
        int64_t pts = -1;
        bool valid = false;
    };

    class Decoder
    {
    public:
        int width = 0, height = 0;

        // Data in pieces of any size. show(picture) is called for every finished picture, in the order they are seen.
        template <class Show>
        bool feed(const uint8_t *data, size_t size, int64_t pts, Show &&show)
        {
            if (pts >= 0)
                m_pts = pts;
            m_data.insert(m_data.end(), data, data + size);
            return run(false, show);
        }
        template <class Show>
        bool flush(Show &&show)
        {
            const bool ok = run(true, show);
            if (m_reference[1].valid)
            {
                show(m_reference[1]);
                m_reference[1].valid = false;
            }
            return ok;
        }

        // 4 bytes per pixel, R first (BT.601, 16-235).
        void toRgba(const Picture &p, uint8_t *out) const
        {
            const int stride = m_mbWidth * 16;
            for (int y = 0; y < height; ++y)
            {
                const uint8_t *l = p.plane[0].data() + y * stride, *cb = p.plane[1].data() + (y / 2) * (stride / 2), *cr = p.plane[2].data() + (y / 2) * (stride / 2);
                for (int x = 0; x < width; ++x, out += 4)
                {
                    const int c = (l[x] - 16) * 76309 + 32768, u = cb[x / 2] - 128, v = cr[x / 2] - 128;
                    out[0] = clip((c + 104597 * v) >> 16);
                    out[1] = clip((c - 25675 * u - 53279 * v) >> 16);
                    out[2] = clip((c + 132201 * u) >> 16);
                    out[3] = 255;
                }
            }
        }

    private:
        static uint8_t clip(int v) { return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }

        std::vector<uint8_t> m_data; // not decoded yet
        int64_t m_pts = -1;
        int m_mbWidth = 0, m_mbHeight = 0;
        uint8_t m_matrix[2][64]{}; // intra, other; in raster order
        Picture m_reference[2], m_other;
        bool m_sequence = false, m_supported = true;

        // this picture
        int m_type = 0, m_fcode[2][2]{}, m_dcPrecision = 0;
        bool m_nonLinear = false, m_intraVlc = false, m_alternate = false;
        Picture *m_target = nullptr;

        static size_t startCode(const std::vector<uint8_t> &d, size_t from)
        {
            for (size_t i = from; i + 3u < d.size(); ++i)
                if (d[i] == 0u && d[i + 1u] == 0u && d[i + 2u] == 1u)
                    return i;
            return d.size();
        }

        // Decodes everything up to the last start code (all of it at the end of the film).
        template <class Show>
        bool run(bool all, Show &&show)
        {
            size_t at = startCode(m_data, 0u);
            while (at < m_data.size())
            {
                const size_t next = startCode(m_data, at + 3u);
                if (next == m_data.size() && !all)
                    break;
                unit(m_data[at + 3u], m_data.data() + at + 4u, next - at - 4u, show);
                at = next;
                if (!m_supported)
                    return false;
            }
            m_data.erase(m_data.begin(), m_data.begin() + static_cast<std::ptrdiff_t>(std::min(at, m_data.size())));
            return true;
        }

        template <class Show>
        void unit(uint8_t code, const uint8_t *data, size_t size, Show &&show)
        {
            Bits b(data, size);
            if (code == 0xB3u) // sequence
            {
                const int w = static_cast<int>(b.get(12)), h = static_cast<int>(b.get(12));
                b.skip(4 + 4 + 18 + 1 + 10 + 1);
                std::memcpy(m_matrix[0], kIntraMatrix, 64);
                std::memset(m_matrix[1], 16, 64);
                for (int k = 0; k < 2; ++k)
                    if (b.get(1))
                        for (int i = 0; i < 64; ++i)
                            m_matrix[k][kZigzag[0][i]] = static_cast<uint8_t>(b.get(8));
                if (w < 16 || h < 16 || w > 1920 || h > 1152)
                {
                    m_supported = false;
                    return;
                }
                if (w != width || h != height)
                {
                    width = w;
                    height = h;
                    m_mbWidth = (w + 15) / 16;
                    m_mbHeight = (h + 15) / 16;
                    for (Picture *p : {&m_reference[0], &m_reference[1], &m_other})
                    {
                        p->plane[0].assign(static_cast<size_t>(m_mbWidth) * m_mbHeight * 256u, 16u);
                        p->plane[1].assign(static_cast<size_t>(m_mbWidth) * m_mbHeight * 64u, 128u);
                        p->plane[2] = p->plane[1];
                        p->valid = false;
                    }
                }
                m_sequence = true;
            }
            else if (code == 0xB5u && m_sequence) // extensions
            {
                const uint32_t kind = b.get(4);
                if (kind == 1u) // sequence
                {
                    b.skip(8 + 1);
                    if (b.get(2) != 1u) // 4:2:0
                        m_supported = false;
                }
                else if (kind == 3u) // matrices
                {
                    for (int k = 0; k < 2; ++k)
                        if (b.get(1))
                            for (int i = 0; i < 64; ++i)
                                m_matrix[k][kZigzag[0][i]] = static_cast<uint8_t>(b.get(8));
                }
                else if (kind == 8u) // picture
                {
                    for (auto &direction : m_fcode)
                        for (int &f : direction)
                            f = static_cast<int>(b.get(4));
                    m_dcPrecision = static_cast<int>(b.get(2));
                    const uint32_t structure = b.get(2);
                    b.skip(1);
                    const bool plain = b.get(1) != 0u, concealment = b.get(1) != 0u;
                    m_nonLinear = b.get(1) != 0u;
                    m_intraVlc = b.get(1) != 0u;
                    m_alternate = b.get(1) != 0u;
                    if (structure != 3u || !plain || concealment)
                        m_supported = false;
                }
            }
            else if (code == 0x00u && m_sequence) // picture
            {
                b.skip(10);
                m_type = static_cast<int>(b.get(3));
                m_target = nullptr;
                if (m_type < 1 || m_type > 3)
                    return;
                if (m_type == 3)
                {
                    if (!m_reference[0].valid && !m_hadTwo)
                        return; // its pictures are missing
                    m_target = &m_other;
                }
                else
                {
                    // The newer reference has waited until now: pictures that are seen before it come after it in the data.
                    if (m_reference[1].valid)
                        show(m_reference[1]);
                    m_hadTwo = m_hadOne;
                    m_hadOne = true;
                    std::swap(m_reference[0], m_reference[1]);
                    m_target = &m_reference[1];
                    m_target->valid = true;
                }
                m_target->pts = m_pts;
                m_pts = -1;
                m_open = m_type == 3;
            }
            else if (code >= 0x01u && code <= 0xAFu && m_target)
                slice(b, code - 1);
            if (m_open && code >= 0x01u && code <= 0xAFu && static_cast<int>(code) == m_mbHeight)
            {
                m_open = false;
                show(m_other);
            }
        }
        bool m_open = false, m_hadOne = false, m_hadTwo = false;

        struct Vector
        {
            int x = 0, y = 0;
        };

        int motion(Bits &b, int fcode, int prediction)
        {
            const Code c = tables().motion[b.peek(11)];
            b.skip(std::max<int>(c.length, 1));
            int delta = c.level;
            if (c.length == 0)
                m_bad = true;
            const int shift = fcode - 1;
            if (delta != 0)
            {
                const bool minus = b.get(1) != 0u;
                if (shift > 0)
                    delta = ((delta - 1) << shift) + static_cast<int>(b.get(shift)) + 1;
                if (minus)
                    delta = -delta;
            }
            const int range = 16 << shift;
            int v = prediction + delta;
            if (v < -range)
                v += 2 * range;
            else if (v >= range)
                v -= 2 * range;
            return v;
        }
        bool m_bad = false;

        void slice(Bits &b, int row)
        {
            if (row >= m_mbHeight)
                return;
            const Tables &t = tables();
            auto scale = [&]
            { const uint32_t code = b.get(5); return m_nonLinear ? static_cast<int>(kNonLinear[code]) : static_cast<int>(code) * 2; };
            int quantiser = scale();
            while (b.get(1))
                b.skip(8);
            int dc[3], address = -1;
            const int dcStart = 128 << m_dcPrecision;
            Vector pmv[2];
            bool forward = false, backward = false, first = true;
            m_bad = false;
            auto resetDc = [&]
            { dc[0] = dc[1] = dc[2] = dcStart; };
            resetDc();
            alignas(16) int16_t block[64];
            while (!b.over())
            {
                if (b.peek(23) == 0u) // the next start code
                    return;
                int step = 0;
                for (;;)
                {
                    const Code c = t.address[b.peek(11)];
                    if (c.length == 0u || b.over())
                        return;
                    b.skip(c.length);
                    if (c.run == 1u)
                        step += 33;
                    else if (c.run == 0u)
                    {
                        step += c.level;
                        break;
                    }
                }
                if (address + step >= m_mbWidth)
                    return;
                if (first)
                    address += step;
                else
                    for (; step > 0; --step)
                    {
                        ++address;
                        if (step == 1)
                            break;
                        // left out: a copy
                        resetDc();
                        if (m_type == 2)
                        {
                            pmv[0] = {};
                            predict(address, row, true, false, pmv);
                        }
                        else
                            predict(address, row, forward, backward, pmv);
                    }
                first = false;

                bool intra = false, pattern = false, quant = false, fwd = false, bwd = false;
                if (!type(b, intra, pattern, quant, fwd, bwd))
                    return;
                if (quant)
                    quantiser = scale();
                if (intra)
                {
                    pmv[0] = pmv[1] = {};
                    forward = backward = false;
                }
                else
                {
                    resetDc();
                    if (m_type == 2 && !fwd)
                    {
                        pmv[0] = {};
                        fwd = true;
                    }
                    else
                        for (int d = 0; d < 2; ++d)
                            if (d == 0 ? fwd : bwd)
                            {
                                pmv[d].x = motion(b, m_fcode[d][0], pmv[d].x);
                                pmv[d].y = motion(b, m_fcode[d][1], pmv[d].y);
                            }
                    if (m_bad)
                        return;
                    forward = fwd;
                    backward = bwd;
                    predict(address, row, fwd, bwd, pmv);
                }
                int coded = intra ? 63 : 0;
                if (pattern)
                {
                    const Code c = t.pattern[b.peek(9)];
                    if (c.length == 0u)
                        return;
                    b.skip(c.length);
                    coded = c.level;
                }
                for (int i = 0; i < 6; ++i)
                {
                    if (!(coded & (32 >> i)))
                        continue;
                    std::memset(block, 0, sizeof(block));
                    const bool flat = coefficients(b, block, intra, i, quantiser, dc);
                    if (m_bad)
                        return;
                    const int plane = i < 4 ? 0 : i - 3, stride = plane == 0 ? m_mbWidth * 16 : m_mbWidth * 8;
                    uint8_t *to = plane == 0 ? m_target->plane[0].data() + (row * 16 + (i >> 1) * 8) * stride + address * 16 + (i & 1) * 8
                                             : m_target->plane[plane].data() + row * 8 * stride + address * 8;
                    if (flat)
                        addFlat(block[0], to, stride, intra);
                    else
                        transform(block, to, stride, intra);
                }
            }
        }

        bool type(Bits &b, bool &intra, bool &pattern, bool &quant, bool &fwd, bool &bwd)
        {
            const uint32_t v = b.peek(6);
            int length = 0;
            auto set = [&](int n, bool q, bool f, bool r, bool p, bool i)
            { length = n; quant = q; fwd = f; bwd = r; pattern = p; intra = i; };
            if (m_type == 1)
            {
                if (v >= 32u)
                    set(1, false, false, false, false, true);
                else if (v >= 16u)
                    set(2, true, false, false, false, true);
            }
            else if (m_type == 2)
            {
                if (v >= 32u)
                    set(1, false, true, false, true, false);
                else if (v >= 16u)
                    set(2, false, false, false, true, false);
                else if (v >= 8u)
                    set(3, false, true, false, false, false);
                else if (v >= 6u)
                    set(5, false, false, false, false, true);
                else if (v >= 4u)
                    set(5, true, true, false, true, false);
                else if (v >= 2u)
                    set(5, true, false, false, true, false);
                else if (v == 1u)
                    set(6, true, false, false, false, true);
            }
            else
            {
                if (v >= 48u)
                    set(2, false, true, true, true, false);
                else if (v >= 32u)
                    set(2, false, true, true, false, false);
                else if (v >= 24u)
                    set(3, false, false, true, true, false);
                else if (v >= 16u)
                    set(3, false, false, true, false, false);
                else if (v >= 12u)
                    set(4, false, true, false, true, false);
                else if (v >= 8u)
                    set(4, false, true, false, false, false);
                else if (v >= 6u)
                    set(5, false, false, false, false, true);
                else if (v >= 4u)
                    set(5, true, true, true, true, false);
                else if (v == 3u)
                    set(6, true, true, false, true, false);
                else if (v == 2u)
                    set(6, true, false, true, true, false);
                else if (v == 1u)
                    set(6, true, false, false, false, true);
            }
            b.skip(length);
            return length != 0;
        }

        // Returns true when only the first coefficient is there.
        bool coefficients(Bits &b, int16_t *block, bool intra, int index, int quantiser, int *dc)
        {
            const Tables &t = tables();
            const uint8_t *scan = kZigzag[m_alternate ? 1 : 0], *matrix = m_matrix[intra ? 0 : 1];
            const auto &codes = t.coef[intra && m_intraVlc ? 1 : 0];
            int n = 0, sum = 0;
            bool flat = true;
            if (intra)
            {
                const int plane = index < 4 ? 0 : index - 3;
                const Code c = plane == 0 ? t.dcLuma[b.peek(11)] : t.dcChroma[b.peek(11)];
                if (c.length == 0u)
                {
                    m_bad = true;
                    return true;
                }
                b.skip(c.length);
                if (c.level != 0u)
                {
                    const int raw = static_cast<int>(b.get(c.level));
                    dc[plane] += raw >= (1 << (c.level - 1)) ? raw : raw - (1 << c.level) + 1;
                }
                sum = dc[plane] * (8 >> m_dcPrecision);
                block[0] = static_cast<int16_t>(sum);
                n = 1;
            }
            for (bool firstOne = !intra;; firstOne = false)
            {
                int run, level;
                if (firstOne && b.peek(1))
                {
                    b.skip(1);
                    run = 0;
                    level = b.get(1) ? -1 : 1;
                }
                else
                {
                    const Code c = codes[b.peek(16)];
                    if (c.length == 0u)
                    {
                        m_bad = true;
                        return true;
                    }
                    b.skip(c.length);
                    if (c.run == 64u)
                        break;
                    if (c.run == 65u)
                    {
                        run = static_cast<int>(b.get(6));
                        level = static_cast<int>(b.get(12));
                        if (level >= 2048)
                            level -= 4096;
                    }
                    else
                    {
                        run = c.run;
                        level = b.get(1) ? -static_cast<int>(c.level) : c.level;
                    }
                }
                n += run;
                if (n > 63 || b.over())
                {
                    m_bad = true;
                    return true;
                }
                const int at = scan[n++];
                int v = (level * 2 + (intra ? 0 : level > 0 ? 1 : -1)) * matrix[at] * quantiser / 32;
                v = std::clamp(v, -2048, 2047);
                block[at] = static_cast<int16_t>(v);
                sum += v;
                flat = flat && at == 0;
            }
            if ((sum & 1) == 0) // mismatch control
            {
                block[63] ^= 1;
                flat = flat && block[63] == 0;
            }
            return flat;
        }

        static void addFlat(int v, uint8_t *to, int stride, bool replace)
        {
            v = (v + 4) >> 3;
            for (int y = 0; y < 8; ++y, to += stride)
                for (int x = 0; x < 8; ++x)
                    to[x] = clip(replace ? v : to[x] + v);
        }

        // Rows, then columns, with the constants 2048 * sqrt(2) * cos(k * pi / 16).
        static void transform(const int16_t *in, uint8_t *to, int stride, bool replace)
        {
            constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
            int m[64];
            for (int i = 0; i < 64; i += 8)
            {
                const int16_t *s = in + i;
                int x0 = (s[0] << 11) + 128, x1 = s[4] << 11, x2 = s[6], x3 = s[2], x4 = s[1], x5 = s[7], x6 = s[5], x7 = s[3], x8;
                x8 = W7 * (x4 + x5); x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
                x8 = W3 * (x6 + x7); x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
                x8 = x0 + x1; x0 -= x1;
                x1 = W6 * (x3 + x2); x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
                x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
                x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
                x2 = static_cast<int>((181LL * (x4 + x5) + 128) >> 8); x4 = static_cast<int>((181LL * (x4 - x5) + 128) >> 8);
                int *o = m + i;
                o[0] = (x7 + x1) >> 8; o[1] = (x3 + x2) >> 8; o[2] = (x0 + x4) >> 8; o[3] = (x8 + x6) >> 8;
                o[4] = (x8 - x6) >> 8; o[5] = (x0 - x4) >> 8; o[6] = (x3 - x2) >> 8; o[7] = (x7 - x1) >> 8;
            }
            for (int i = 0; i < 8; ++i)
            {
                const int *s = m + i;
                int x0 = (s[0] << 8) + 8192, x1 = s[32] << 8, x2 = s[48], x3 = s[16], x4 = s[8], x5 = s[56], x6 = s[40], x7 = s[24], x8;
                x8 = W7 * (x4 + x5) + 4; x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
                x8 = W3 * (x6 + x7) + 4; x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
                x8 = x0 + x1; x0 -= x1;
                x1 = W6 * (x3 + x2) + 4; x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
                x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
                x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
                x2 = static_cast<int>((181LL * (x4 + x5) + 128) >> 8); x4 = static_cast<int>((181LL * (x4 - x5) + 128) >> 8);
                const int o[8] = {(x7 + x1) >> 14, (x3 + x2) >> 14, (x0 + x4) >> 14, (x8 + x6) >> 14,
                                  (x8 - x6) >> 14, (x0 - x4) >> 14, (x3 - x2) >> 14, (x7 - x1) >> 14};
                uint8_t *p = to + i;
                for (int y = 0; y < 8; ++y, p += stride)
                    *p = clip(replace ? o[y] : *p + o[y]);
            }
        }

        // One block of a reference picture, moved by half pixels. average: the mean of two directions.
        static void copy(const uint8_t *from, int planeWidth, int planeHeight, int x, int y, int mvx, int mvy, int size, uint8_t *to, bool average)
        {
            int sx = x + (mvx >> 1), sy = y + (mvy >> 1);
            int hx = mvx & 1, hy = mvy & 1;
            sx = std::clamp(sx, 0, planeWidth - size); // correct films never point outside
            sy = std::clamp(sy, 0, planeHeight - size);
            hx = sx + size < planeWidth ? hx : 0;
            hy = sy + size < planeHeight ? hy : 0;
            const uint8_t *s = from + sy * planeWidth + sx;
            uint8_t *d = to;
            const int below = hy * planeWidth;
            for (int j = 0; j < size; ++j, s += planeWidth, d += planeWidth)
            {
                uint8_t line[16];
                if (hx && hy)
                    for (int i = 0; i < size; ++i)
                        line[i] = static_cast<uint8_t>((s[i] + s[i + 1] + s[i + below] + s[i + below + 1] + 2) >> 2);
                else if (hx || hy)
                {
                    const uint8_t *o = s + (hx ? 1 : below);
                    for (int i = 0; i < size; ++i)
                        line[i] = static_cast<uint8_t>((s[i] + o[i] + 1) >> 1);
                }
                else
                    std::memcpy(line, s, static_cast<size_t>(size));
                if (average)
                    for (int i = 0; i < size; ++i)
                        d[i] = static_cast<uint8_t>((d[i] + line[i] + 1) >> 1);
                else
                    std::memcpy(d, line, static_cast<size_t>(size));
            }
        }

        void predict(int column, int row, bool fwd, bool bwd, const Vector *pmv)
        {
            const int w = m_mbWidth * 16, h = m_mbHeight * 16;
            bool average = false;
            for (int d = 0; d < 2; ++d)
            {
                if (!(d == 0 ? fwd : bwd))
                    continue;
                // P pictures look at the older of the two, B pictures at the older (forward) and the newer one (backward)
                const Picture &from = m_reference[m_type == 2 ? 0 : d];
                const Vector v = pmv[d];
                copy(from.plane[0].data(), w, h, column * 16, row * 16, v.x, v.y, 16, m_target->plane[0].data() + row * 16 * w + column * 16, average);
                for (int p = 1; p < 3; ++p)
                    copy(from.plane[p].data(), w / 2, h / 2, column * 8, row * 8, v.x / 2, v.y / 2, 8, m_target->plane[p].data() + row * 8 * (w / 2) + column * 8, average);
                average = true;
            }
        }
    };
}
