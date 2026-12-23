#pragma once
// FNR3-UPLOAD: whole blocks of 4-bit textures (32x16 pixels, 256 bytes in GS memory) written in one go.
// The boxer faces and bodies on the choose-a-boxer screen are 4-bit; pixel by pixel a new boxer held the drawing up
// for about 150 ms on a phone. The order inside a block and of the blocks in a page is taken from the normal pixel
// writer, so both always agree.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fnr3t4
{
    using Write = void (*)(uint8_t *data, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    struct Order
    {
        uint16_t from[512];  // for each 4-bit place of a block: y << 5 | x of the pixel that lies there
        uint8_t block[8][4]; // the block's number in its page (128x128 pixels: 4 blocks across, 8 down)
    };

    inline Order makeOrder(Write write)
    {
        Order o{};
        alignas(8) static uint8_t page[8192];
        std::memset(page, 0, sizeof(page));
        for (uint32_t y = 0; y < 16u; ++y)
            for (uint32_t x = 0; x < 32u; ++x)
            {
                write(page, 0u, 2u, x, y, 15u);
                for (uint32_t n = 0; n < 512u; ++n)
                    if ((page[n >> 1] >> ((n & 1u) * 4u)) & 15u)
                        o.from[n] = static_cast<uint16_t>(y << 5 | x);
                write(page, 0u, 2u, x, y, 0u);
            }
        for (uint32_t by = 0; by < 8u; ++by)
            for (uint32_t bx = 0; bx < 4u; ++bx)
            {
                write(page, 0u, 2u, bx * 32u, by * 16u, 15u);
                for (uint32_t b = 0; b < 32u; ++b)
                    for (uint32_t i = 0; i < 256u; ++i)
                        if (page[b * 256u + i])
                            o.block[by][bx] = static_cast<uint8_t>(b);
                write(page, 0u, 2u, bx * 32u, by * 16u, 0u);
            }
        return o;
    }

    // Writes `blockRows` rows of blocks: rrw pixels wide (a multiple of 32) from pixel (dsax, y), both on block edges.
    // src: the packed pixels as the game sends them, rrw / 2 bytes per row, low half of a byte first.
    inline void writeBlocks(const Order &o, uint8_t *vram, size_t vramMask, uint32_t dbp, uint32_t dbw,
                            uint32_t dsax, uint32_t y, uint32_t rrw, uint32_t blockRows, const uint8_t *src)
    {
        const uint32_t stride = rrw / 2u;
        uint32_t at[512]; // where in a block's 16 rows of source each 4 bits come from, and how far to shift
        uint8_t shift[512];
        for (uint32_t n = 0; n < 512u; ++n)
        {
            at[n] = (o.from[n] >> 5) * stride + ((o.from[n] & 31u) >> 1);
            shift[n] = static_cast<uint8_t>((o.from[n] & 1u) * 4u);
        }
        const uint32_t pagesPerRow = dbw / 2u > 0u ? dbw / 2u : 1u;
        for (uint32_t r = 0; r < blockRows; ++r)
        {
            const uint32_t by = y / 16u + r;
            const uint8_t *rowSrc = src + static_cast<size_t>(r) * 16u * stride;
            for (uint32_t c = 0; c < rrw / 32u; ++c)
            {
                const uint32_t bx = dsax / 32u + c;
                const uint32_t block = dbp + ((by >> 3) * pagesPerRow + (bx >> 2)) * 32u + o.block[by & 7u][bx & 3u];
                uint8_t *dst = vram + ((static_cast<size_t>(block) * 256u) & vramMask);
                const uint8_t *s = rowSrc + c * 16u;
                for (uint32_t j = 0; j < 256u; ++j)
                {
                    const uint32_t lo = (s[at[j * 2u]] >> shift[j * 2u]) & 15u;
                    const uint32_t hi = (s[at[j * 2u + 1u]] >> shift[j * 2u + 1u]) & 15u;
                    dst[j] = static_cast<uint8_t>(lo | hi << 4);
                }
            }
        }
    }

    // Any other piece of a 4-bit picture (small menu and name textures are sent whole every picture, in sizes that
    // do not fill blocks): row by row with one look into a table per pixel, instead of the general pixel writer.
    struct Rows
    {
        uint16_t at[128 * 128]; // where pixel (x, y) of a page lies, counted in 4-bit places
    };

    inline Rows makeRows(const Order &o)
    {
        Rows t{};
        uint16_t place[512];
        for (uint32_t n = 0; n < 512u; ++n)
            place[o.from[n]] = static_cast<uint16_t>(n);
        for (uint32_t y = 0; y < 128u; ++y)
            for (uint32_t x = 0; x < 128u; ++x)
                t.at[y * 128u + x] = static_cast<uint16_t>(o.block[y >> 4][x >> 5] * 512u + place[(y & 15u) << 5 | (x & 31u)]);
        return t;
    }

    // `pixels` pixels from src (two per byte, low half first) into the rectangle that starts at (dsax, dsay) and is rrw
    // wide, beginning at its pixel (column, row). vramMask: size of the memory in bytes - 1.
    inline void writeStream(const Rows &t, uint8_t *vram, size_t vramMask, uint32_t dbp, uint32_t dbw, uint32_t dsax, uint32_t dsay,
                            uint32_t rrw, uint32_t column, uint32_t row, const uint8_t *src, uint32_t pixels)
    {
        const uint32_t stride = dbw * 64u / 128u; // pages in a row of pages, as the pixel writer counts them
        const size_t mask = vramMask * 2u + 1u;
        uint32_t k = 0u;
        while (k < pixels)
        {
            const uint32_t y = dsay + row;
            const uint16_t *rowAt = &t.at[(y & 127u) * 128u];
            const uint32_t rowPage = (y >> 7) * stride;
            uint32_t x = dsax + column;
            const uint32_t xEnd = pixels - k < rrw - column ? x + (pixels - k) : dsax + rrw;
            while (x < xEnd)
            {
                const size_t base = (static_cast<size_t>(dbp) + static_cast<size_t>(rowPage + (x >> 7)) * 32u) << 9;
                const uint32_t end = xEnd < ((x >> 7) + 1u) << 7 ? xEnd : ((x >> 7) + 1u) << 7;
                for (uint32_t i = x & 127u; x < end; ++x, ++i, ++k)
                {
                    const size_t a = (base + rowAt[i]) & mask;
                    const uint32_t v = (src[k >> 1] >> ((k & 1u) * 4u)) & 15u;
                    const uint32_t shift = static_cast<uint32_t>(a & 1u) * 4u;
                    uint8_t &b = vram[a >> 1];
                    b = static_cast<uint8_t>((b & ~(15u << shift)) | (v << shift));
                }
            }
            column = 0u;
            ++row;
        }
    }
}
