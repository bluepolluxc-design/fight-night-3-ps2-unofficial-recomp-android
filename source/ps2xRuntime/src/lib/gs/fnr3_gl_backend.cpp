// FNR3-GL: see fnr3_gl_backend.h.
#include "../fnr3_gfx_thread.h" // FNR3-GFX
#include "../fnr3_android.h" // FNR3-ANDROID
#include <bitset>
#include <memory>
#include <utility>
#include <cstdlib>
#include "runtime/gs/fnr3_gl_backend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <emmintrin.h>
#endif

extern std::atomic<uint64_t> g_fnr3ProfHost[12]; // FNR3-PROF, gs_cpu_backend.cpp

using namespace fnr3gl;

extern std::atomic<bool> g_fnr3TraceHotkeyRequest; // gs_frontend.cpp

namespace
{
    constexpr uint32_t kVram = 4u * 1024u * 1024u;
    constexpr uint32_t kTargetHeight = 512u;

    // FNR3-RES: how much finer than a PS2 the pictures are drawn, PS2X_RES = 1 (448 lines, the game's own), 1.5, 2 or 2.5. All
    // places and sizes in this file are the GS's; only what GL is told goes through fpx(). Pictures that move to or from local
    // memory are made smaller or larger on the way.
    float g_res = 1.0f; // set when the backend starts
    float resSetting()
    {
        const char *e = std::getenv("PS2X_RES");
        const float v = e ? static_cast<float>(std::atof(e)) : 1.0f;
        return v >= 2.25f ? 2.5f : v >= 1.75f ? 2.0f : v >= 1.25f ? 1.5f : 1.0f;
    }
    inline bool fine() { return g_res != 1.0f; }
    inline GLsizei fpx(uint32_t v) { return static_cast<GLsizei>(static_cast<float>(v) * g_res + 0.5f); }

    // FNR3-MSAA: PS2X_MSAA = 2 or 4 samples in every dot of the picture with the 3D scene (640 wide, 32 bits), so the edges of the
    // boxers, the ring and the ropes come out soft. Two ways:
    // - phones: GL_EXT_multisampled_render_to_texture. The samples live only in the graphics chip's own fast memory; the texture always
    //   holds the finished picture. Without the extension it stays off (storing all the samples would be too slow there).
    // - PC: buffers with samples beside the texture, copied when somebody reads the picture (Settle).
    GLsizei g_samples = 0;
    bool g_samplesInTile = false;
    constexpr GLenum kRenderbuffer = 0x8D41u, kDepth24 = 0x81A6u, kDepth16 = 0x81A5u, kMaxSamples = 0x8D57u;
    struct SampleApi
    {
        void(FNR3_GLAPI *GenRenderbuffers)(GLsizei, GLuint *) = nullptr;
        void(FNR3_GLAPI *BindRenderbuffer)(GLenum, GLuint) = nullptr;
        void(FNR3_GLAPI *Storage)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
        void(FNR3_GLAPI *FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
        void(FNR3_GLAPI *FramebufferTexture2DMultisample)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei) = nullptr; // in tile only
        void(FNR3_GLAPI *GetIntegerv)(GLenum, GLint *) = nullptr;
    } g_ms;
    bool hasSamples(uint32_t fbw, uint32_t psm) { return g_samples != 0 && fbw == 10u && (psm == GS_PSM_CT32 || psm == GS_PSM_CT24); }
    GLuint sampleBuffer(GLenum format, uint32_t fbw)
    {
        GLuint id = 0;
        g_ms.GenRenderbuffers(1, &id);
        g_ms.BindRenderbuffer(kRenderbuffer, id);
        g_ms.Storage(kRenderbuffer, g_samples, format, fpx(fbw * 64u), fpx(kTargetHeight));
        return id;
    }
    GLuint g_plainTex = 0, g_plainFbo = 0; // a picture in the GS's own size, on its way from or to local memory
    uint32_t g_plainWidth = 0;
    constexpr size_t kVboBytes = 4u * 1024u * 1024u;

    // Calls f for every page in the set; most sets hold a few of the 512.
    template <class F>
    inline void forPages(const std::bitset<512> &pages, F &&f)
    {
        uint64_t words[8];
        static_assert(sizeof(pages) == sizeof(words));
        std::memcpy(words, &pages, sizeof(words));
        for (uint32_t i = 0; i < 8u; ++i)
            for (uint64_t w = words[i]; w; w &= w - 1u)
                f(i * 64u + static_cast<uint32_t>(std::countr_zero(w)));
    }
    // Textures kept beyond the frame that used them, in texels (4 bytes each).
    constexpr uint64_t kMaxCachedTexels = 24u * 1024u * 1024u;

    uint32_t g_timeSample = 0u; // the drawing thread only

    // FNR3-MEMO: the game builds each boxer's skin again for every picture: one sprite copies the plain skin into a work
    // texture, a second adds the bruises. The same pictures go in almost every time, so the result is kept by what went in
    // (source pages, palette, what was there before, where and how) and copied back the next time. The drawing thread only.
    struct SpriteMemo
    {
        std::shared_ptr<std::vector<uint8_t>> bytes = std::make_shared<std::vector<uint8_t>>();
        std::vector<uint64_t> pages; // each page's number (FNR3-PAGEHASH)
        uint64_t lastUse = 0;
    };
    std::unordered_map<uint64_t, SpriteMemo> g_spriteMemo;
    // FNR3-PAGEHASH: a page's contents as a number, good as long as the page has the version it was made for. The skins of the boxers
    // (and of everybody else in the ring between two rounds) go copy -> add -> texture; each step used to read all of it again.
    uint64_t g_pageHash[512]{}, g_pageHashVersion[512]{};
    uint64_t g_spriteMemoNew = 0, g_spritePlain = 0; // made anew; kinds that are never kept
    std::bitset<512> g_spriteKnown; // pages the last small sprite filled with contents whose number is known
    // FNR3-WAITING: such a result is copied into local memory only when somebody reads or changes those pages (Fill). Nearly always the
    // next skin is made in the same place first, and the texture it became is recognized by its numbers.
    std::bitset<512> g_waiting;
    struct WaitingPage
    {
        std::shared_ptr<const std::vector<uint8_t>> from;
        size_t at = 0;
    };
    WaitingPage g_waitingPages[512];
    bool pageHashes()
    {
        static const bool s_on = [] { const char *e = std::getenv("PS2X_PAGE_HASH"); return !e || e[0] != '0'; }();
        return s_on;
    }
    uint64_t g_spriteMemoClock = 0, g_spriteMemoBytes = 0, g_spriteMemoHits = 0;

    double nowMs()
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t mix(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xff51afd7ed558ccdull;
        return h ^ (h >> 32);
    }

    uint64_t hashBytes(const void *data, size_t size, uint64_t seed)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        uint64_t a = seed ^ 0x9E3779B97F4A7C15ull, b = seed + 0xC2B2AE3D27D4EB4Full, c = ~seed, d = seed * 31u + size;
        size_t i = 0;
        for (; i + 32 <= size; i += 32)
        {
            uint64_t w[4];
            std::memcpy(w, p + i, 32);
            a = (a ^ w[0]) * 0x9FB21C651E98DF25ull;
            b = (b ^ w[1]) * 0xD6E8FEB86659FD93ull;
            c = (c ^ w[2]) * 0xff51afd7ed558ccdull;
            d = (d ^ w[3]) * 0xc4ceb9fe1a85ec53ull;
            a ^= a >> 29;
            b ^= b >> 31;
            c ^= c >> 30;
            d ^= d >> 28;
        }
        for (; i + 4 <= size; i += 4)
        {
            uint32_t w;
            std::memcpy(&w, p + i, 4);
            a = (a ^ w) * 0x9FB21C651E98DF25ull;
            a ^= a >> 29;
        }
        return mix(mix(mix(a, b), c), d);
    }

    bool indexed8(uint32_t psm) { return psm == GS_PSM_T8 || psm == GS_PSM_T8H; }
    bool indexed4(uint32_t psm) { return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH; }
    bool sixteen(uint32_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S; }

    void pageSize(uint32_t psm, uint32_t &w, uint32_t &h)
    {
        w = 64u;
        h = 32u;
        if (sixteen(psm))
            h = 64u;
        else if (psm == GS_PSM_T8)
        {
            w = 128u;
            h = 64u;
        }
        else if (psm == GS_PSM_T4)
        {
            w = 128u;
            h = 128u;
        }
    }

    // Where each pixel of an 8 KB page sits, by storage format: byte offset (nibble offset for T4). Asked from the
    // runtime's own accessors, so both sides always agree.
    struct PageTable
    {
        uint32_t w = 64, h = 32;
        std::vector<uint16_t> at; // w * h
        bool ready = false;
    };

    const PageTable &pageTable(uint32_t psm)
    {
        static PageTable tables[64];
        PageTable &t = tables[psm & 63u];
        if (t.ready)
            return t;
        pageSize(psm, t.w, t.h);
        t.at.assign(t.w * t.h, 0u);
        std::vector<uint8_t> mem(kVram, 0u);
        const uint32_t unitBits = psm == GS_PSM_T4 ? 4u : psm == GS_PSM_T8 ? 8u : sixteen(psm) ? 16u : 32u;
        const uint32_t units = 8192u * 8u / unitBits;
        const uint32_t mask = unitBits == 32u ? 0xFFFFFFu : (1u << unitBits) - 1u;
        GSMem::TexturePageCache cache;
        std::vector<uint32_t> index(t.w * t.h, 0u);
        for (uint32_t shift = 0; shift < 14u; shift += (unitBits >= 16u ? 14u : unitBits))
        {
            for (uint32_t u = 0; u < units; ++u)
            {
                const uint32_t v = (u >> shift) & mask;
                if (unitBits == 4u)
                {
                    uint8_t &b = mem[u / 2u];
                    b = (u & 1u) ? static_cast<uint8_t>((b & 0x0Fu) | (v << 4u)) : static_cast<uint8_t>((b & 0xF0u) | v);
                }
                else if (unitBits == 8u)
                    mem[u] = static_cast<uint8_t>(v);
                else if (unitBits == 16u)
                {
                    const uint16_t x = static_cast<uint16_t>(v);
                    std::memcpy(&mem[u * 2u], &x, 2);
                }
                else
                    std::memcpy(&mem[u * 4u], &v, 4);
            }
            uint32_t plain = psm;
            if (psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
                plain = GS_PSM_CT32; // these live in the top byte of CT32 words
            GSMem::TexturePageCache fresh;
            for (uint32_t y = 0; y < t.h; ++y)
                for (uint32_t x = 0; x < t.w; ++x)
                    index[y * t.w + x] |= (GSMem::ReadTexture(fresh, mem.data(), plain, 0u, t.w / 64u, x, y) & mask) << shift;
        }
        for (size_t i = 0; i < index.size(); ++i)
            t.at[i] = static_cast<uint16_t>(unitBits == 4u ? index[i] : index[i] * (unitBits / 8u));
        t.ready = true;
        return t;
    }

    // Calls f(x, address) for each pixel of a row; address = byte (T4: nibble) offset in local memory.
    template <typename F>
    void forRow(const PageTable &t, uint32_t psm, uint32_t bp, uint32_t bw, uint32_t y, uint32_t x0, uint32_t x1, F &&f)
    {
        const uint32_t stride = std::max(1u, bw * 64u / t.w);
        const uint16_t *row = &t.at[(y % t.h) * t.w];
        const uint32_t rowPage = (y / t.h) * stride;
        const bool nibbles = psm == GS_PSM_T4;
        const uint32_t blockShift = nibbles ? 9u : 8u;
        const uint32_t mask = nibbles ? kVram * 2u - 1u : kVram - 1u;
        for (uint32_t x = x0; x < x1;)
        {
            const uint32_t page = rowPage + x / t.w;
            const uint32_t base = (bp + page * 32u) << blockShift;
            const uint32_t end = std::min(x1, (x / t.w + 1u) * t.w);
            for (uint32_t i = x % t.w; x < end; ++x, ++i)
                f(x, (base + row[i]) & mask);
        }
    }

    uint32_t from5551(uint32_t c)
    {
        return ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | ((c & 0x8000u) << 16);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint32_t psm, uint32_t texel)
    {
        const bool black = (texel & 0xFFFFFFu) == 0u;
        if (psm == GS_PSM_CT24 || psm == GS_PSM_Z24)
            return (texel & 0xFFFFFFu) | ((texa.aem && black ? 0u : static_cast<uint32_t>(texa.ta0)) << 24);
        if (sixteen(psm))
            return (texel & 0xFFFFFFu) |
                   (((texel & 0x80000000u) ? static_cast<uint32_t>(texa.ta1) : (texa.aem && black ? 0u : static_cast<uint32_t>(texa.ta0))) << 24);
        return texel;
    }

    uint32_t effectiveZtst(uint64_t test)
    {
        return ((test >> 16) & 1u) == 0u ? 1u : static_cast<uint32_t>((test >> 17) & 3u);
    }

    enum ProgramBits : uint32_t
    {
        kTme = 1u << 0,
        kTfxShift = 1,          // 2 bits
        kTcc = 1u << 3,
        kAtstShift = 4,         // 3 bits, 1 = always
        kAlphaInverse = 1u << 7, // second pass: only the pixels that fail
        kFge = 1u << 8,
        kSrcMulShift = 9,       // 0 none, 1 by source alpha, 2 by a constant
        kFbaOut = 1u << 11,
        kManual = 1u << 12,     // wrap modes the sampler does not have
        kManualLinear = 1u << 13,
        kTargetTexture = 1u << 14,
        kDate = 1u << 15,
        kDatm = 1u << 16,
    };

    const char *kVertexShader = R"(
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aTex;
layout(location = 2) in vec4 aCol;
layout(location = 3) in float aFog;
uniform vec4 uScale;
EDGE out vec3 vTex;
EDGE out vec4 vCol;
EDGE out float vFog;
void main()
{
    gl_Position = vec4(aPos.xy * uScale.xy + uScale.zw, aPos.z * 2.0 - 1.0, 1.0);
    vTex = aTex;
    vCol = aCol * 255.0;
    vFog = aFog;
}
)";

    const char *kFragmentShader = R"(
uniform sampler2D uTex;
uniform vec4 uTexSize;   // texture size in texels (S, T scale), 1 / GL texture size
uniform ivec4 uRegion;   // MINU MINV MAXU MAXV
uniform ivec4 uWrap;     // WMS WMT width height
uniform vec4 uFogColor;
uniform float uAref;
uniform float uSrcScale;
uniform float uRes;
uniform sampler2D uDest;
EDGE in vec3 vTex;
EDGE in vec4 vCol;
EDGE in float vFog;
layout(location = 0) out vec4 oColor;

#ifdef MANUAL
int wrapOne(int c, int mode, int size, int lo, int hi)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return clamp(c, lo, hi);
    return (c & lo) | hi;
}
vec4 fetchAt(ivec2 c)
{
    ivec2 w = ivec2(wrapOne(c.x, uWrap.x, uWrap.z, uRegion.x, uRegion.z), wrapOne(c.y, uWrap.y, uWrap.w, uRegion.y, uRegion.w));
    return texelFetch(uTex, w, 0);
}
#ifdef FINE_TARGET
// The texture is a picture with uRes pixels per texel: whole texels wrap, the place inside one stays.
vec4 fetchFine(vec2 texel)
{
    vec2 whole = floor(texel);
    ivec2 c = ivec2(whole);
    ivec2 w = ivec2(wrapOne(c.x, uWrap.x, uWrap.z, uRegion.x, uRegion.z), wrapOne(c.y, uWrap.y, uWrap.w, uRegion.y, uRegion.w));
    return texelFetch(uTex, ivec2((vec2(w) + texel - whole) * uRes), 0);
}
#endif
vec4 sampleTex(vec2 texel)
{
#ifdef FINE_TARGET
#ifdef MANUAL_LINEAR
    vec2 p = texel * uRes - 0.5;
    vec2 b = floor(p);
    vec2 f = p - b;
    vec2 a = (b + 0.5) / uRes, n = (b + 1.5) / uRes;
    return mix(mix(fetchFine(a), fetchFine(vec2(n.x, a.y)), f.x), mix(fetchFine(vec2(a.x, n.y)), fetchFine(n), f.x), f.y);
#else
    return fetchFine(texel);
#endif
#elif defined(MANUAL_LINEAR)
    vec2 p = texel - 0.5;
    vec2 b = floor(p);
    vec2 f = p - b;
    ivec2 i = ivec2(b);
    return mix(mix(fetchAt(i), fetchAt(i + ivec2(1, 0)), f.x), mix(fetchAt(i + ivec2(0, 1)), fetchAt(i + ivec2(1, 1)), f.x), f.y);
#else
    return fetchAt(ivec2(texel));
#endif
}
#else
vec4 sampleTex(vec2 texel) { return texture(uTex, texel * uTexSize.zw); }
#endif

void main()
{
#ifdef DATE
    if ((texelFetch(uDest, ivec2(gl_FragCoord.xy), 0).a > 0.998 ? 1 : 0) != DATE) discard;
#endif
    vec4 v = floor(vCol + 0.002);
    vec4 c = v;
#ifdef TME
    float q = vTex.z;
    if (abs(q) <= 1.0e-8) q = 1.0;
    vec4 t = sampleTex(vTex.xy / q * uTexSize.xy) * 255.0;
#ifdef TARGET_TEXTURE
    t.a *= 128.0 / 255.0;
#endif
    t = floor(t + 0.5);
#if TFX == 0
    c.rgb = floor(t.rgb * v.rgb / 128.0);
    c.a = TCC == 1 ? floor(t.a * v.a / 128.0) : v.a;
#elif TFX == 1
    c.rgb = t.rgb;
    c.a = TCC == 1 ? t.a : v.a;
#elif TFX == 2
    c.rgb = floor(t.rgb * v.rgb / 128.0) + v.a;
    c.a = TCC == 1 ? t.a + v.a : v.a;
#else
    c.rgb = floor(t.rgb * v.rgb / 128.0) + v.a;
    c.a = TCC == 1 ? t.a : v.a;
#endif
    c = min(c, vec4(255.0));
#endif
#if ATST != 1
    bool pass =
#if ATST == 0
        false;
#elif ATST == 2
        c.a < uAref;
#elif ATST == 3
        c.a <= uAref;
#elif ATST == 4
        c.a == uAref;
#elif ATST == 5
        c.a >= uAref;
#elif ATST == 6
        c.a > uAref;
#else
        c.a != uAref;
#endif
#ifdef ALPHA_INVERSE
    pass = !pass;
#endif
    if (!pass) discard;
#endif
#ifdef FGE
    float fog = floor(vFog + 0.002);
    c.rgb = floor(c.rgb * fog / 256.0) + floor(uFogColor.rgb * (255.0 - fog) / 256.0);
#endif
#if SRCMUL == 1
    c.rgb = floor(c.rgb * c.a / 128.0);
#elif SRCMUL == 2
    c.rgb = floor(c.rgb * uSrcScale / 128.0);
#endif
#ifdef FBA_OUT
    oColor = vec4(c.rgb / 255.0, 1.0);
#else
    oColor = vec4(c.rgb / 255.0, min(c.a / 128.0, 1.0));
#endif
}
)";
}

float fnr3PictureScale() { return g_res; } // for the window (ps2_runtime.cpp)

Fnr3GlBackend::Fnr3GlBackend(Api::GetProc getProc, bool gles) : m_gles(gles), m_getProc(getProc)
{
    g_res = resSetting();
    if (const char *missing = gl.load(getProc))
    {
        std::fprintf(stderr, "[fnr3:gl] missing function %s, GPU drawing off\n", missing);
        return;
    }
    std::fprintf(stderr, "[fnr3:gl] %s | %s | %s\n", reinterpret_cast<const char *>(gl.GetString(GL_VENDOR)),
                 reinterpret_cast<const char *>(gl.GetString(GL_RENDERER)), reinterpret_cast<const char *>(gl.GetString(GL_VERSION)));
    gl.GenVertexArrays(1, &m_vao);
    gl.BindVertexArray(m_vao);
    gl.GenBuffers(kBuffers, m_vbo);
    for (GLuint id : m_vbo)
    {
        gl.BindBuffer(GL_ARRAY_BUFFER, id);
        gl.BufferData(GL_ARRAY_BUFFER, kVboBytes, nullptr, GL_STREAM_DRAW);
    }
    for (GLuint i = 0; i < 4u; ++i)
        gl.EnableVertexAttribArray(i);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.Disable(GL_DITHER);
    gl.Disable(GL_CULL_FACE);
    gl.Enable(GL_SCISSOR_TEST);
    gl.Enable(GL_DEPTH_TEST);
    m_cpu.SetAsync(false);
    m_cpu.SetRasterThreads(1); // draws at once, so local memory is always current
    m_pageVersion.fill(1u);
    m_ready = true;
    if (const char *e = std::getenv("PS2X_MSAA"); e && std::atoi(e) >= 2) // FNR3-MSAA
    {
        const auto get = [&](auto &to, const char *name) { to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(getProc(name)); return to != nullptr; };
        const char *extensions = m_gles ? reinterpret_cast<const char *>(gl.GetString(0x1F03u)) : nullptr;
        g_samplesInTile = extensions && std::strstr(extensions, "GL_EXT_multisampled_render_to_texture");
        bool all = get(g_ms.GenRenderbuffers, "glGenRenderbuffers") && get(g_ms.BindRenderbuffer, "glBindRenderbuffer") &&
                   get(g_ms.FramebufferRenderbuffer, "glFramebufferRenderbuffer") && get(g_ms.GetIntegerv, "glGetIntegerv") &&
                   get(g_ms.Storage, g_samplesInTile ? "glRenderbufferStorageMultisampleEXT" : "glRenderbufferStorageMultisample");
        if (g_samplesInTile)
            all = get(g_ms.FramebufferTexture2DMultisample, "glFramebufferTexture2DMultisampleEXT") && all;
        GLint most = 0;
        if (all)
            g_ms.GetIntegerv(kMaxSamples, &most);
        g_samples = all && (g_samplesInTile || !m_gles) ? std::min<GLint>(std::atoi(e) >= 4 ? 4 : 2, most) : 0;
        if (g_samples < 2)
            g_samples = 0;
        std::fprintf(stderr, "[fnr3:msaa] asked for %s, %d samples (%s, at most %d here)\n", e, g_samples,
                     g_samples == 0 ? "not possible on this device" : g_samplesInTile ? "inside the graphics chip" : "own buffers", most);
    }
    std::fprintf(stderr, "[fnr3:gl] pictures are drawn at %.1f times the PS2's size (%d lines)\n", g_res, fpx(448u));
}

Fnr3GlBackend::~Fnr3GlBackend() = default;

void Fnr3GlBackend::Warn(const char *what, const GSDrawState &s)
{
    ++stats.unsupported;
    uint32_t &n = m_warned[what];
    if (n++ < 3u)
        std::fprintf(stderr, "[fnr3:gl] not supported yet: %s (frame=%x,%u,%x,%x tex0=%x,%u,%x alpha=%llx test=%llx)\n", what,
                     s.context.frame.fbp, s.context.frame.fbw, s.context.frame.psm, s.context.frame.fbmsk, s.context.tex0.tbp0,
                     s.context.tex0.tbw, s.context.tex0.psm, static_cast<unsigned long long>(s.context.alpha),
                     static_cast<unsigned long long>(s.context.test));
}

// ---- pages ---------------------------------------------------------------------------------------------

// Brings local memory up to date in these pages (FNR3-WAITING).
void Fnr3GlBackend::Fill(const Pages &pages)
{
    const Pages now = pages & g_waiting;
    if (now.none())
        return;
    g_waiting &= ~now;
    forPages(now, [&](uint32_t p)
             {
                 std::memcpy(m_vram + static_cast<size_t>(p) * 8192u, g_waitingPages[p].from->data() + g_waitingPages[p].at, 8192u);
                 g_waitingPages[p].from.reset(); });
    m_cpu.TextureFlush(); // its texture page copy may hold the old bytes
}

uint64_t Fnr3GlBackend::PageHash(uint32_t page)
{
    if (!pageHashes() || g_pageHashVersion[page] != m_pageVersion[page])
    {
        if (g_waiting.test(page))
            Fill(Pages{}.set(page));
        g_pageHash[page] = hashBytes(m_vram + static_cast<size_t>(page) * 8192u, 8192u, 0x5EED0F5B12ull);
        g_pageHashVersion[page] = m_pageVersion[page];
    }
    return g_pageHash[page];
}

const Fnr3GlBackend::Pages &Fnr3GlBackend::Span(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    // The same few rectangles come back all the time.
    static std::unordered_map<uint64_t, Pages> known;
    const uint64_t key = mix(mix((static_cast<uint64_t>(base) << 32) | (bw << 8) | psm, (static_cast<uint64_t>(x0) << 32) | y0),
                             (static_cast<uint64_t>(x1) << 32) | y1);
    if (known.size() > 50000u)
        known.clear();
    auto [it, isNew] = known.try_emplace(key);
    Pages &pages = it->second;
    if (!isNew)
        return pages;
    const PageTable &t = pageTable(psm);
    const uint32_t stride = std::max(1u, bw * 64u / t.w);
    const uint32_t blockShift = psm == GS_PSM_T4 ? 9u : 8u;
    // Block by block (8x8 texels is the smallest): a base inside a page spills into the next one only where it does.
    for (uint32_t y = y0 & ~7u; y <= y1; y += 8u)
        for (uint32_t x = x0 & ~7u; x <= x1; x += 8u)
        {
            const uint32_t block = base + ((y / t.h) * stride + x / t.w) * 32u + (t.at[(y % t.h) * t.w + x % t.w] >> blockShift);
            pages.set((block >> 5) & 511u);
        }
    return pages;
}

Fnr3GlBackend::Pages Fnr3GlBackend::TransferPages(const GSTransferCommand &c, bool source) const
{
    const uint32_t w = c.trxreg.rrw, h = c.trxreg.rrh;
    if (!w || !h)
        return {};
    if (source)
        return Span(c.bitbltbuf.sbp, std::max<uint32_t>(1u, c.bitbltbuf.sbw), c.bitbltbuf.spsm, c.trxpos.ssax, c.trxpos.ssay,
                    c.trxpos.ssax + w - 1u, c.trxpos.ssay + h - 1u);
    return Span(c.bitbltbuf.dbp, std::max<uint32_t>(1u, c.bitbltbuf.dbw), c.bitbltbuf.dpsm, c.trxpos.dsax, c.trxpos.dsay,
                c.trxpos.dsax + w - 1u, c.trxpos.dsay + h - 1u);
}

// The pages a rectangle fills completely.
Fnr3GlBackend::Pages Fnr3GlBackend::WholePages(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (!(psm == GS_PSM_CT32 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_T8 || psm == GS_PSM_T4))
        return {};
    const PageTable &t = pageTable(psm);
    x0 = (x0 + t.w - 1u) / t.w;
    y0 = (y0 + t.h - 1u) / t.h;
    x1 = (x1 + 1u) / t.w;
    y1 = (y1 + 1u) / t.h;
    if ((base & 31u) != 0u || x1 * t.w > bw * 64u || x0 >= x1 || y0 >= y1)
        return {};
    Pages pages;
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x)
            pages.set((base / 32u + y * (bw * 64u / t.w) + x) & 511u);
    return pages;
}

void Fnr3GlBackend::CpuWillRead(const Pages &pages)
{
    TakeBack(pages);
    Fill(pages);
}

// Only what the GPU drew.
void Fnr3GlBackend::TakeBack(const Pages &pages)
{
    for (auto &t : m_targets)
        if ((t->owned & pages).any())
            ReadBack(*t);
}

// Local memory is about to change in these pages.
// The pages in whole are written from end to end: what a picture had there is not worth reading back.
void Fnr3GlBackend::CpuWrote(const Pages &pages, const Pages &whole, bool fill)
{
    // FNR3-SMALL: the 16-bit pictures are steps of the game's blur, used at once. Memory the game writes there later is textures
    // again: the rest of such a page is not worth stopping the GPU for.
    for (auto &t : m_targets)
        t->owned &= t->psm == GS_PSM_CT16 ? ~pages : ~whole;
    if (m_palette.waits && pages.test((m_palette.tex0.cbp >> 5) & 511u))
        ResolveClut();
    TakeBack(pages);
    if (fill)
        Fill(pages);
    for (auto &t : m_targets)
        t->valid &= ~pages;
    const uint64_t version = ++m_nextVersion;
    forPages(pages, [&](uint32_t p) { m_pageVersion[p] = version; });
}

namespace
{
    // FNR3-RES
    void plainPicture(Api &gl, uint32_t w)
    {
        if (!g_plainTex)
        {
            gl.GenTextures(1, &g_plainTex);
            gl.GenFramebuffers(1, &g_plainFbo);
        }
        if (g_plainWidth == w)
            return;
        g_plainWidth = w;
        gl.BindTexture(GL_TEXTURE_2D, g_plainTex);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), kTargetHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.BindFramebuffer(GL_FRAMEBUFFER, g_plainFbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_plainTex, 0);
    }
    // The picture of `from` in the GS's own size; afterwards that is the one to read from.
    void shrink(Api &gl, GLuint from, uint32_t w)
    {
        gl.ActiveTexture(GL_TEXTURE0);
        plainPicture(gl, w); // may bind a texture: the callers forget which one was bound
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, from);
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, g_plainFbo);
        gl.Disable(GL_SCISSOR_TEST);
        gl.BlitFramebuffer(0, 0, fpx(w), fpx(kTargetHeight), 0, 0, static_cast<GLint>(w), kTargetHeight, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        gl.Enable(GL_SCISSOR_TEST);
        gl.BindFramebuffer(GL_FRAMEBUFFER, g_plainFbo);
    }
}

void Fnr3GlBackend::ReadBack(Target &t)
{
    ResolveClut();
    Fill(t.owned);
    ++stats.readbacks;
#ifdef FNR3_RB
    std::fprintf(stderr, "[rb] fbp=%x,%u,%x owned %zu\n", t.fbp, t.fbw, t.psm, t.owned.count());
#endif
    const uint32_t w = t.fbw * 64u;
    std::vector<uint32_t> px(w * kTargetHeight);
    BindTarget(t, nullptr);
    if (fine())
        shrink(gl, t.fbos[0], w);
    gl.ReadPixels(0, 0, static_cast<GLsizei>(w), kTargetHeight, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    if (fine())
        m_slots[kSlotFbo] = m_slots[kSlotTexture] = ~0ull;
    const PageTable &table = pageTable(t.psm);
    const uint64_t version = ++m_nextVersion;
    const uint32_t rows = kTargetHeight / table.h, cols = w / table.w;
    for (uint32_t py = 0; py < rows; ++py)
        for (uint32_t pcol = 0; pcol < cols; ++pcol)
        {
            const uint32_t page = (t.fbp + py * cols + pcol) & 511u;
            if (!t.owned.test(page))
                continue;
            m_pageVersion[page] = version;
            g_pageHashVersion[page] = 0u;
            for (uint32_t y = 0; y < table.h; ++y)
                forRow(table, t.psm, t.fbp * 32u, t.fbw, py * table.h + y, pcol * table.w, (pcol + 1u) * table.w, [&](uint32_t x, uint32_t at)
                       {
                           const uint32_t c = px[(py * table.h + y) * w + x];
                           const uint32_t a = ((c >> 24) * 128u + 127u) / 255u;
                           if (sixteen(t.psm))
                           {
                               const uint16_t v = static_cast<uint16_t>(((c >> 3) & 0x1Fu) | ((c >> 6) & 0x3E0u) | ((c >> 9) & 0x7C00u) | (a >= 128u ? 0x8000u : 0u));
                               std::memcpy(m_vram + at, &v, 2);
                           }
                           else if (t.psm == GS_PSM_CT24)
                               std::memcpy(m_vram + at, &c, 3);
                           else
                           {
                               const uint32_t v = (c & 0xFFFFFFu) | (a << 24);
                               std::memcpy(m_vram + at, &v, 4);
                           }
                       });
        }
    t.owned.reset();
    m_cpu.TextureFlush(); // its texture page copy may hold the old bytes
}

void Fnr3GlBackend::LoadFromVram(Target &t, const Pages &pages)
{
    Fill(pages);
    if (t.samplesNew) // FNR3-MSAA: only some pages change
        Settle(t);
    t.samplesOld = true;
    ++stats.targetLoads;
    const uint32_t w = t.fbw * 64u;
    const PageTable &table = pageTable(t.psm);
    const uint32_t cols = w / table.w, rows = kTargetHeight / table.h;
    gl.ActiveTexture(GL_TEXTURE0);
    if (fine())
    {
        plainPicture(gl, w);
        m_slots[kSlotTexture] = m_slots[kSlotFbo] = ~0ull;
        BindTex(g_plainTex);
    }
    else
        BindTex(t.tex);
    std::vector<uint32_t> px(w * table.h);
    for (uint32_t py = 0; py < rows; ++py)
    {
        uint32_t first = cols, last = 0;
        for (uint32_t pcol = 0; pcol < cols; ++pcol)
            if (pages.test((t.fbp + py * cols + pcol) & 511u))
            {
                first = std::min(first, pcol);
                last = pcol;
            }
        if (first == cols)
            continue;
        // Pages of the row that are already right are left alone.
        for (uint32_t pcol = first; pcol <= last; ++pcol)
        {
            if (!pages.test((t.fbp + py * cols + pcol) & 511u))
                continue;
            for (uint32_t y = 0; y < table.h; ++y)
                forRow(table, t.psm, t.fbp * 32u, t.fbw, py * table.h + y, pcol * table.w, (pcol + 1u) * table.w, [&](uint32_t x, uint32_t at)
                       {
                           uint32_t c;
                           if (sixteen(t.psm))
                           {
                               uint16_t v;
                               std::memcpy(&v, m_vram + at, 2);
                               c = from5551(v);
                           }
                           else
                               std::memcpy(&c, m_vram + at, 4);
                           const uint32_t a = t.psm == GS_PSM_CT24 ? 255u : std::min(255u, ((c >> 24) * 255u + 64u) / 128u);
                           px[y * table.w + (x - pcol * table.w)] = (c & 0xFFFFFFu) | (a << 24);
                       });
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(pcol * table.w), static_cast<GLint>(py * table.h), static_cast<GLsizei>(table.w),
                             static_cast<GLsizei>(table.h), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        }
    }
    if (!fine())
        return;
    // A whole picture (a film) is made larger smoothly; single pages must not mix with what is around them.
    BindTarget(t, nullptr);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, g_plainFbo);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, t.fbos[0]);
    gl.Disable(GL_SCISSOR_TEST);
    const bool wide = pages.count() >= cols * 13u;
    for (uint32_t py = 0; py < rows; ++py)
        for (uint32_t pcol = 0; pcol < cols; ++pcol)
        {
            uint32_t end = pcol;
            while (end < cols && pages.test((t.fbp + py * cols + end) & 511u))
                ++end;
            if (end == pcol)
                continue;
            const uint32_t x0 = pcol * table.w, x1 = end * table.w, y0 = py * table.h, y1 = y0 + table.h;
            gl.BlitFramebuffer(static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLint>(x1), static_cast<GLint>(y1),
                               fpx(x0), fpx(y0), fpx(x1), fpx(y1), GL_COLOR_BUFFER_BIT, wide ? GL_LINEAR : GL_NEAREST);
            pcol = end;
        }
    gl.Enable(GL_SCISSOR_TEST);
    m_slots[kSlotFbo] = ~0ull;
}

// ---- targets -------------------------------------------------------------------------------------------

Fnr3GlBackend::Target &Fnr3GlBackend::GetTarget(const GSFrameReg &frame)
{
    for (auto &t : m_targets)
        if (t->fbp == frame.fbp && t->fbw == frame.fbw && t->psm == frame.psm)
            return *t;
    auto t = std::make_unique<Target>();
    t->fbp = frame.fbp;
    t->fbw = frame.fbw;
    t->psm = frame.psm;
    gl.GenTextures(1, &t->tex);
    gl.ActiveTexture(GL_TEXTURE0);
    BindTex(t->tex);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fpx(t->fbw * 64u), fpx(kTargetHeight), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    std::fprintf(stderr, "[fnr3:gl] new picture buffer fbp=%x width=%u psm=%x\n", t->fbp, t->fbw * 64u, t->psm);
    m_targets.push_back(std::move(t));
    return *m_targets.back();
}

Fnr3GlBackend::Depth &Fnr3GlBackend::GetDepth(const GSZbufReg &zbuf, uint32_t fbw)
{
    for (auto &d : m_depths)
        if (d->zbp == zbuf.zbp && d->fbw == fbw && d->psm == zbuf.psm)
            return *d;
    auto d = std::make_unique<Depth>();
    d->zbp = zbuf.zbp;
    d->fbw = fbw;
    d->psm = zbuf.psm;
    gl.GenTextures(1, &d->tex);
    gl.ActiveTexture(GL_TEXTURE0);
    BindTex(d->tex);
    // 16-bit depth keeps the GS's own rounding, so surfaces that tie on a PS2 also tie here.
    if (sixteen(zbuf.psm))
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, fpx(fbw * 64u), fpx(kTargetHeight), 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr);
    else
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, fpx(fbw * 64u), fpx(kTargetHeight), 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    std::fprintf(stderr, "[fnr3:gl] new depth buffer zbp=%x width=%u psm=%x\n", d->zbp, fbw * 64u, d->psm);
    m_depths.push_back(std::move(d));
    return *m_depths.back();
}

// FNR3-MSAA: tex gets what was drawn into the samples.
void Fnr3GlBackend::Settle(Target &t)
{
    if (!t.samplesNew)
        return;
    t.samplesNew = false;
    BindTarget(t, nullptr);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, t.sampleFbos.begin()->second);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, t.fbos[0]);
    gl.Disable(GL_SCISSOR_TEST);
    const GLint w = fpx(t.fbw * 64u), h = fpx(kTargetHeight);
    gl.BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.Enable(GL_SCISSOR_TEST);
    gl.BindFramebuffer(GL_FRAMEBUFFER, t.fbos[0]);
    m_slots[kSlotFbo] = t.fbos[0];
}

void Fnr3GlBackend::BindForDrawing(Target &t, Depth *depth)
{
    if (!hasSamples(t.fbw, t.psm))
    {
        BindTarget(t, depth);
        return;
    }
    if (depth && !depth->samples)
        depth->samples = sampleBuffer(sixteen(depth->psm) ? kDepth16 : kDepth24, depth->fbw);
    if (!g_samplesInTile && !t.samples)
        t.samples = sampleBuffer(GL_RGBA8, t.fbw);
    GLuint &fbo = t.sampleFbos[depth ? depth->samples : 0u];
    const bool made = fbo == 0u;
    if (made)
    {
        gl.GenFramebuffers(1, &fbo);
        gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
        if (g_samplesInTile)
            g_ms.FramebufferTexture2DMultisample(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0, g_samples);
        else
            g_ms.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, kRenderbuffer, t.samples);
        if (depth)
            g_ms.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, kRenderbuffer, depth->samples);
        if (const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER); status != GL_FRAMEBUFFER_COMPLETE)
        {
            std::fprintf(stderr, "[fnr3:msaa] buffer with samples not usable: %x, off\n", status);
            g_samples = 0;
            m_slots[kSlotFbo] = ~0ull;
            BindTarget(t, depth);
            return;
        }
        m_slots[kSlotFbo] = fbo;
    }
    if (!g_samplesInTile && t.samplesOld)
    {
        const GLuint into = fbo;
        BindTarget(t, nullptr);
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, t.fbos[0]);
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, into);
        gl.Disable(GL_SCISSOR_TEST);
        const GLint w = fpx(t.fbw * 64u), h = fpx(kTargetHeight);
        gl.BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        gl.Enable(GL_SCISSOR_TEST);
        gl.BindFramebuffer(GL_FRAMEBUFFER, into);
        m_slots[kSlotFbo] = into;
        t.samplesOld = false;
    }
    else if (!made && Changed(kSlotFbo, fbo))
    {
        gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
        ++stats.fboSwitches;
    }
    t.samplesNew = !g_samplesInTile;
}

void Fnr3GlBackend::BindTarget(Target &t, Depth *depth)
{
    if (t.samplesNew)
        Settle(t);
    const GLuint depthTex = depth ? depth->tex : 0u;
    GLuint &fbo = t.fbos[depthTex];
    if (fbo)
    {
        if (Changed(kSlotFbo, fbo))
        {
            gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
            ++stats.fboSwitches;
        }
        return;
    }
    gl.GenFramebuffers(1, &fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
    m_slots[kSlotFbo] = fbo;
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
    if (depthTex)
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
    const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE)
        std::fprintf(stderr, "[fnr3:gl] picture buffer not usable: %x\n", status);
}

// ---- textures ------------------------------------------------------------------------------------------

GLuint Fnr3GlBackend::DecodeTexture(const GSDrawState &s, uint32_t &w, uint32_t &h)
{
    const GSTex0Reg &tex = s.context.tex0;
    w = s.textureWidth;
    h = s.textureHeight;
    const uint32_t psm = tex.psm;
    const uint32_t bw = std::max<uint32_t>(tex.tbw, 1u);
    const bool isIndexed = indexed8(psm) || indexed4(psm);

    const Pages pages = Span(tex.tbp0, bw, psm, 0u, 0u, w - 1u, h - 1u);
    TakeBack(pages);
    uint32_t clut[256];
    bool haveClut = false;
    const auto needClut = [&]()
    {
        if (!haveClut)
        {
            ResolveClut();
            m_cpu.ExpandCurrentClut(s, clut);
            haveClut = true;
        }
    };
    uint64_t look = mix(mix(psm, (static_cast<uint64_t>(w) << 32) | h), (static_cast<uint64_t>(s.texa.ta0) << 16) | (s.texa.ta1 << 8) | (s.texa.aem ? 1u : 0u));
    if (isIndexed)
    {
        // FNR3-LAZY
        const bool plain = m_palette.plain && indexed8(psm) && tex.cpsm == GS_PSM_CT32 && tex.csm == 0u && (tex.csa & 15u) == 0u;
        uint64_t hash = m_palette.hash;
        if (!plain || !m_palette.known)
        {
            needClut();
            hash = hashBytes(clut, indexed4(psm) ? 64u : 1024u, 0x5bd1e995u);
            if (plain)
            {
                m_palette.known = true;
                m_palette.hash = hash;
                m_paletteHashes[m_palette.tex0.cbp & 16383u] = {m_palette.version, hash};
            }
        }
        look = mix(look, hash);
    }
    uint64_t version = 0;
    forPages(pages, [&](uint32_t p) { version = std::max(version, m_pageVersion[p]); });

    TextureUse &use = m_textureUses[mix(look, (static_cast<uint64_t>(tex.tbp0) << 8) | bw)];
    if (use.tex && use.versionSum == version)
    {
        auto it = m_textureCache.find(use.content);
        if (it != m_textureCache.end())
        {
            it->second.lastUse = m_frame;
            ++stats.texHits;
            return it->second.tex;
        }
    }

    // Memory changed (the game streams its textures every picture): look the contents up, as they lie in memory.
    ++stats.texRehash;
    const double t0 = nowMs();
    const PageTable &table = pageTable(psm);
    uint64_t content = look;
    const bool wholeBlocks = !(psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH);
    if (wholeBlocks)
    {
        if (pageHashes() && (tex.tbp0 & 31u) == 0u && w % table.w == 0u && h % table.h == 0u) // FNR3-PAGEHASH: whole pages
        {
            const uint32_t stride = std::max(1u, bw * 64u / table.w);
            content = mix(look, 0x9A6E5ull);
            for (uint32_t y = 0; y < h / table.h; ++y)
                for (uint32_t x = 0; x < w / table.w; ++x)
                    content = mix(content + 1u, PageHash((tex.tbp0 / 32u + y * stride + x) & 511u));
        }
        else if (pageHashes() && (pages & ~g_waiting).none()) // a piece of what the sprites made: no need to bring it into memory to know it
        {
            content = mix(mix(look, 0x9A6E6ull), (static_cast<uint64_t>(tex.tbp0) << 8) | bw);
            forPages(pages, [&](uint32_t p) { content = mix(content + 1u, PageHash(p)); });
        }
        else
        {
        Fill(pages);
        const uint32_t blockW = psm == GS_PSM_T4 ? 32u : psm == GS_PSM_T8 || sixteen(psm) ? 16u : 8u;
        const uint32_t blockH = psm == GS_PSM_T4 || psm == GS_PSM_T8 ? 16u : 8u;
        const uint32_t stride = std::max(1u, bw * 64u / table.w), shift = psm == GS_PSM_T4 ? 9u : 8u;
        uint64_t h1 = look, h2 = ~look, h3 = look * 31u, h4 = look + 0x9E3779B97F4A7C15ull;
        for (uint32_t y = 0; y < h; y += blockH)
            for (uint32_t x = 0; x < w; x += blockW)
            {
                const uint32_t block = tex.tbp0 + ((y / table.h) * stride + x / table.w) * 32u + (table.at[(y % table.h) * table.w + x % table.w] >> shift);
                const uint8_t *q = m_vram + ((block & 16383u) << 8);
                for (uint32_t i = 0; i < 256u; i += 32u)
                {
                    uint64_t v[4];
                    std::memcpy(v, q + i, 32);
                    h1 = (h1 ^ v[0]) * 0x9FB21C651E98DF25ull;
                    h2 = (h2 ^ v[1]) * 0xD6E8FEB86659FD93ull;
                    h3 = (h3 ^ v[2]) * 0xff51afd7ed558ccdull;
                    h4 = (h4 ^ v[3]) * 0xc4ceb9fe1a85ec53ull;
                    h1 ^= h1 >> 29;
                    h2 ^= h2 >> 31;
                    h3 ^= h3 >> 30;
                    h4 ^= h4 >> 28;
                }
            }
        content = mix(mix(mix(h1, h2), h3), h4);
        }
        if (auto it = m_textureCache.find(content); it != m_textureCache.end() && it->second.tex)
        {
            use.versionSum = version;
            use.content = content;
            use.tex = it->second.tex;
            it->second.lastUse = m_frame;
            stats.hashMs += nowMs() - t0;
            return use.tex;
        }
    }
    Fill(pages);
    if (isIndexed)
    {
        m_indices.resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y)
        {
            uint8_t *out = &m_indices[static_cast<size_t>(y) * w];
            if (psm == GS_PSM_T8)
                forRow(table, psm, tex.tbp0, bw, y, 0u, w, [&](uint32_t x, uint32_t at) { out[x] = m_vram[at]; });
            else if (psm == GS_PSM_T4)
                forRow(table, psm, tex.tbp0, bw, y, 0u, w, [&](uint32_t x, uint32_t at) { out[x] = (m_vram[at >> 1] >> ((at & 1u) * 4u)) & 15u; });
            else
                forRow(table, psm, tex.tbp0, bw, y, 0u, w, [&](uint32_t x, uint32_t at)
                       {
                           const uint8_t v = m_vram[at | 3u];
                           out[x] = psm == GS_PSM_T8H ? v : psm == GS_PSM_T4HL ? (v & 15u) : (v >> 4);
                       });
        }
        if (!wholeBlocks)
            content = hashBytes(m_indices.data(), m_indices.size(), look);
    }
    else
    {
        m_scratch.resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y)
        {
            uint32_t *out = &m_scratch[static_cast<size_t>(y) * w];
            if (sixteen(psm))
                forRow(table, psm, tex.tbp0, bw, y, 0u, w, [&](uint32_t x, uint32_t at)
                       {
                           uint16_t v;
                           std::memcpy(&v, m_vram + at, 2);
                           out[x] = applyTexa(s.texa, psm, from5551(v));
                       });
            else
                forRow(table, psm, tex.tbp0, bw, y, 0u, w, [&](uint32_t x, uint32_t at)
                       {
                           uint32_t v;
                           std::memcpy(&v, m_vram + at, 4);
                           out[x] = applyTexa(s.texa, psm, v);
                       });
        }

    }
    stats.hashMs += nowMs() - t0;
    use.versionSum = version;
    use.content = content;
    TextureEntry &entry = m_textureCache[content];
    use.tex = entry.tex;
    entry.lastUse = m_frame;
    if (entry.tex)
        return entry.tex;

    const double t1 = nowMs();
    if (isIndexed)
    {
        needClut();
        m_scratch.resize(m_indices.size());
        for (size_t i = 0; i < m_indices.size(); ++i)
            m_scratch[i] = clut[m_indices[i]];
    }
    gl.GenTextures(1, &entry.tex);
    entry.w = w;
    entry.h = h;
    entry.texels = w * h;
    m_cachedTexels += entry.texels;
    BindTex(entry.tex);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, m_scratch.data());
    use.tex = entry.tex;
    ++stats.texDecodes;
    stats.texDecodeTexels += entry.texels;
    stats.decodeMs += nowMs() - t1;
    return entry.tex;
}

// Copies a target into m_copyTex.
void Fnr3GlBackend::CopyPicture(Target &t)
{
    const GLint w = fpx(t.fbw * 64u), h = fpx(kTargetHeight);
    if (!m_copyTex)
    {
        gl.GenTextures(1, &m_copyTex);
        gl.GenFramebuffers(1, &m_copyFbo);
    }
    if (m_copyWidth != w)
    {
        BindTex(m_copyTex);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        m_samplers.erase(m_copyTex);
        m_copyWidth = w;
    }
    BindTarget(t, nullptr);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, t.fbos[0]);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, m_copyFbo);
    gl.FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_copyTex, 0);
    gl.Disable(GL_SCISSOR_TEST);
    gl.BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.Enable(GL_SCISSOR_TEST);
    m_slots[kSlotFbo] = ~0ull;
}

Fnr3GlBackend::Bound Fnr3GlBackend::BindTexture(const GSDrawState &s, const Target &drawTarget)
{
    Bound bound;
    const GSTex0Reg &tex = s.context.tex0;
    const Pages pages = Span(tex.tbp0, std::max<uint32_t>(tex.tbw, 1u), tex.psm, 0u, 0u, s.textureWidth - 1u, s.textureHeight - 1u);
    gl.ActiveTexture(GL_TEXTURE0);
    for (auto &t : m_targets)
    {
        if ((t->owned & pages).none())
            continue;
        const bool sameLayout = t->fbp * 32u == tex.tbp0 && t->fbw == tex.tbw &&
                                (t->psm == tex.psm || (t->psm == GS_PSM_CT32 && tex.psm == GS_PSM_CT24));
        if (!sameLayout)
        {
            ReadBack(*t);
            continue;
        }
        bound.fromTarget = true;
        bound.w = t->fbw * 64u;
        bound.h = kTargetHeight;
        bound.tex = t->tex;
        if (t->samplesNew)
            Settle(*t);
        if (t.get() == &drawTarget)
        {
            // A picture that samples itself reads a copy.
            CopyPicture(*t);
            bound.tex = m_copyTex;
        }
        BindTex(bound.tex);
        return bound;
    }
    bound.tex = DecodeTexture(s, bound.w, bound.h);
    BindTex(bound.tex);
    return bound;
}

// ---- drawing -------------------------------------------------------------------------------------------

Fnr3GlBackend::Program &Fnr3GlBackend::GetProgram(uint32_t key)
{
    auto it = m_programs.find(key);
    if (it != m_programs.end())
        return it->second;
    std::string head = m_gles ? "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n" : "#version 330 core\n";
    std::string defs;
    if (key & kTme)
        defs += "#define TME\n";
    defs += "#define TFX " + std::to_string((key >> kTfxShift) & 3u) + "\n";
    defs += "#define TCC " + std::to_string((key & kTcc) ? 1 : 0) + "\n";
    defs += "#define ATST " + std::to_string((key >> kAtstShift) & 7u) + "\n";
    defs += "#define SRCMUL " + std::to_string((key >> kSrcMulShift) & 3u) + "\n";
    if (key & kAlphaInverse)
        defs += "#define ALPHA_INVERSE\n";
    if (key & kFge)
        defs += "#define FGE\n";
    if (key & kFbaOut)
        defs += "#define FBA_OUT\n";
    if (key & kManual)
        defs += "#define MANUAL\n";
    if (key & kManualLinear)
        defs += "#define MANUAL_LINEAR\n";
    if (key & kDate)
        defs += (key & kDatm) ? "#define DATE 1\n" : "#define DATE 0\n";
    if (key & kTargetTexture)
        defs += "#define TARGET_TEXTURE\n";
    if ((key & kTargetTexture) && fine())
        defs += "#define FINE_TARGET\n";
    // FNR3-MSAA: at an edge the place in the texture is taken inside the triangle, not beside it
    const std::string edge = g_samples != 0 ? "#define EDGE centroid\n" : "#define EDGE\n";
    auto compile = [&](GLenum type, const char *body)
    {
        const std::string text = head + edge + defs + body;
        const char *src = text.c_str();
        const GLuint id = gl.CreateShader(type);
        gl.ShaderSource(id, 1, &src, nullptr);
        gl.CompileShader(id);
        GLint ok = 0;
        gl.GetShaderiv(id, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[2048] = {};
            gl.GetShaderInfoLog(id, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[fnr3:gl] shader %x failed: %s\n", key, log);
        }
        return id;
    };
    Program p;
    const GLuint vs = compile(GL_VERTEX_SHADER, kVertexShader);
    const GLuint fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
    p.id = gl.CreateProgram();
    gl.AttachShader(p.id, vs);
    gl.AttachShader(p.id, fs);
    gl.LinkProgram(p.id);
    GLint ok = 0;
    gl.GetProgramiv(p.id, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[2048] = {};
        gl.GetProgramInfoLog(p.id, sizeof(log) - 1, nullptr, log);
        std::fprintf(stderr, "[fnr3:gl] program %x failed: %s\n", key, log);
    }
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    gl.UseProgram(p.id);
    m_slots[kSlotProgram] = ~0ull;
    for (auto &row : p.kept)
        for (float &value : row)
            value = -12345.0f;
    gl.Uniform1i(gl.GetUniformLocation(p.id, "uTex"), 0);
    gl.Uniform1i(gl.GetUniformLocation(p.id, "uDest"), 1);
    if (const GLint res = gl.GetUniformLocation(p.id, "uRes"); res >= 0)
        gl.Uniform1f(res, g_res);
    p.scale = gl.GetUniformLocation(p.id, "uScale");
    p.texSize = gl.GetUniformLocation(p.id, "uTexSize");
    p.region = gl.GetUniformLocation(p.id, "uRegion");
    p.wrap = gl.GetUniformLocation(p.id, "uWrap");
    p.fogColor = gl.GetUniformLocation(p.id, "uFogColor");
    p.aref = gl.GetUniformLocation(p.id, "uAref");
    p.srcScale = gl.GetUniformLocation(p.id, "uSrcScale");
    return m_programs.emplace(key, p).first->second;
}

bool Fnr3GlBackend::DrawsOnGpu(const GSDrawState &s)
{
    const GSFrameReg &f = s.context.frame;
    // FNR3-SMALL: 16-bit ones of any width are pictures too (the game shrinks its picture step by step for a blur). Small 32-bit
    // ones are textures being put together, which are then read in another format: those stay in memory.
    if (f.fbw != 0u && f.fbw < 8u && f.psm == GS_PSM_CT16)
    {
        static const bool on = [] { const char *e = std::getenv("PS2X_GL_SMALL"); return !e || e[0] != '0'; }();
        return on;
    }
    return f.fbw >= 8u && (f.psm == GS_PSM_CT32 || f.psm == GS_PSM_CT24 || f.psm == GS_PSM_CT16 || f.psm == GS_PSM_CT16S);
}

void Fnr3GlBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
        return;
    ++stats.prims;
    if (!DrawsOnGpu(batch.state))
    {
        FlushDraws();
        ++stats.cpuPrims;
        const double t0 = nowMs();
        const GSDrawState &s = batch.state;
        const GSContext &c = s.context;
        if (s.prim.tme)
        {
            // A sprite with whole texel coordinates reads only the part it names (the game's textures often fill half of theirs).
            uint32_t right = s.textureWidth - 1u, bottom = s.textureHeight - 1u;
            if (s.prim.type == GS_PRIM_SPRITE && s.prim.fst && !s.linearFilter)
            {
                right = std::min<uint32_t>(right, std::max(batch.vertices[0].u, batch.vertices[1].u) >> 4);
                bottom = std::min<uint32_t>(bottom, std::max(batch.vertices[0].v, batch.vertices[1].v) >> 4);
                if (right != 0u && (std::max(batch.vertices[0].u, batch.vertices[1].u) & 15u) == 0u && right != s.textureWidth - 1u)
                    --right; // the end itself is not read
                if (bottom != 0u && (std::max(batch.vertices[0].v, batch.vertices[1].v) & 15u) == 0u && bottom != s.textureHeight - 1u)
                    --bottom;
            }
            CpuWillRead(Span(c.tex0.tbp0, std::max<uint32_t>(c.tex0.tbw, 1u), c.tex0.psm, 0u, 0u, right, bottom));
        }
        Pages whole;
        if (s.prim.type == GS_PRIM_SPRITE && !s.prim.abe && c.frame.fbmsk == 0u && (c.test & 0x4001u) == 0u && effectiveZtst(c.test) == 1u)
        {
            const GSVertex &a = batch.vertices[0], &b = batch.vertices[1];
            const int ofx = c.xyoffset.ofx >> 4, ofy = c.xyoffset.ofy >> 4;
            const int x0 = std::max<int>(static_cast<int>(std::ceil(std::min(a.x, b.x))) - ofx, c.scissor.x0), y0 = std::max<int>(static_cast<int>(std::ceil(std::min(a.y, b.y))) - ofy, c.scissor.y0);
            const int x1 = std::min<int>(static_cast<int>(std::max(a.x, b.x)) - ofx - 1, c.scissor.x1), y1 = std::min<int>(static_cast<int>(std::max(a.y, b.y)) - ofy - 1, c.scissor.y1);
            if (x0 >= 0 && y0 >= 0 && x1 >= x0 && y1 >= y0)
                whole = WholePages(c.frame.fbp * 32u, std::max<uint32_t>(c.frame.fbw, 1u), c.frame.psm, x0, y0, x1, y1);
        }
        const Pages target = Span(c.frame.fbp * 32u, std::max<uint32_t>(c.frame.fbw, 1u), c.frame.psm, c.scissor.x0, c.scissor.y0,
                                  std::max(c.scissor.x0, c.scissor.x1), std::max(c.scissor.y0, c.scissor.y1));
        Pages same; // FNR3-PAGEHASH: known now, and nothing is written before the sprite has looked at it
        forPages(target, [&](uint32_t p) { same[p] = g_pageHashVersion[p] == m_pageVersion[p]; });
        CpuWrote(target, whole, false);
        ResolveClut();
        forPages(same, [&](uint32_t p)
                 {
                     if (g_pageHashVersion[p] != 0u) // 0: a picture was read back into it
                         g_pageHashVersion[p] = m_pageVersion[p]; });
        g_spriteKnown.reset();
        if (!FastSprite(batch))
        {
            Fill(g_waiting);
            m_cpu.Submit(batch);
            ++stats.slowSprites;
            NoteSlowSprite(batch);
        }
        else
            m_cpu.TextureFlush();
        forPages(target & ~g_spriteKnown, [&](uint32_t p) { g_pageHashVersion[p] = 0u; });
        stats.cpuMs += nowMs() - t0;
        return;
    }

    if (m_hasState)
    {
        // Same registers: the triangles go into one draw. (A false difference in padding only costs a draw call.)
        const_cast<GSPrimitiveBatch &>(batch).state.prim.type = PrimKind(batch.state.prim.type);
        if (std::memcmp(&m_state, &batch.state, sizeof(GSDrawState)) != 0 || m_vertices.size() > 60000u)
            FlushDraws();
    }
    if (!m_hasState)
    {
        std::memcpy(static_cast<void *>(&m_state), &batch.state, sizeof(GSDrawState));
        m_state.prim.type = PrimKind(batch.state.prim.type);
        m_hasState = true;
    }
    BuildVertices(m_state, batch, compareMode, m_vertices);
}

namespace
{
    // FNR3-SIMD: a texture's rows as they are seen, w x h texels (rounded up to whole 16x4 or 8x2 columns).
    void linearT8(const uint8_t *vram, uint32_t tbp, uint32_t bw, uint32_t w, uint32_t h, std::vector<uint8_t> &out, uint32_t &pitch)
    {
        const PageTable &t = pageTable(GS_PSM_T8);
        const uint32_t stride = std::max(1u, bw * 64u / t.w);
        pitch = (w + 15u) & ~15u;
        h = (h + 3u) & ~3u;
        out.resize(static_cast<size_t>(pitch) * h);
        uint8_t place[16][16]; // where in its 64 bytes a texel lies
        for (uint32_t y = 0; y < 16u; ++y)
            for (uint32_t x = 0; x < 16u; ++x)
                place[y][x] = static_cast<uint8_t>(t.at[static_cast<size_t>(y) * t.w + x] & 63u);
        for (uint32_t y = 0; y < h; y += 4u)
            for (uint32_t x = 0; x < pitch; x += 16u)
            {
                const uint32_t page = tbp * 256u + ((y / t.h) * stride + x / t.w) * 8192u;
                const uint8_t *src = vram + ((page + (t.at[static_cast<size_t>(y % t.h) * t.w + x % t.w] & ~63u)) & (kVram - 1u));
                uint8_t *dst = out.data() + static_cast<size_t>(y) * pitch + x;
#if defined(__aarch64__)
                const uint8x16x4_t column = {{vld1q_u8(src), vld1q_u8(src + 16), vld1q_u8(src + 32), vld1q_u8(src + 48)}};
                for (uint32_t r = 0; r < 4u; ++r)
                    vst1q_u8(dst + static_cast<size_t>(r) * pitch, vqtbl4q_u8(column, vld1q_u8(place[(y & 15u) + r])));
#else
                for (uint32_t r = 0; r < 4u; ++r)
                    for (uint32_t i = 0; i < 16u; ++i)
                        dst[static_cast<size_t>(r) * pitch + i] = src[place[(y & 15u) + r][i]];
#endif
            }
    }

    void linearCt32(const uint8_t *vram, uint32_t tbp, uint32_t bw, uint32_t w, uint32_t h, std::vector<uint32_t> &out, uint32_t &pitch)
    {
        const PageTable &t = pageTable(GS_PSM_CT32);
        const uint32_t stride = std::max(1u, bw * 64u / t.w);
        pitch = (w + 7u) & ~7u;
        h = (h + 1u) & ~1u;
        out.resize(static_cast<size_t>(pitch) * h);
        for (uint32_t y = 0; y < h; y += 2u)
            for (uint32_t x = 0; x < pitch; x += 8u)
            {
                const uint32_t page = tbp * 256u + ((y / t.h) * stride + x / t.w) * 8192u;
                const uint8_t *src = vram + ((page + t.at[static_cast<size_t>(y % t.h) * t.w + x % t.w]) & (kVram - 1u));
                uint32_t *dst = out.data() + static_cast<size_t>(y) * pitch + x;
                for (uint32_t i = 0; i < 4u; ++i)
                {
                    std::memcpy(dst + i * 2u, src + i * 16u, 8u);
                    std::memcpy(dst + pitch + i * 2u, src + i * 16u + 8u, 8u);
                }
            }
    }
}

// The game rebuilds its compressed skin and cloth textures with nearest-filtered copies (CT32, T8 or T4 to CT32, plain or
// added). Same result as the general CPU path, without its per-pixel work.
// Says once which kinds of small drawings still go the slow way; many of them at once start a recording (when allowed).
void Fnr3GlBackend::NoteSlowSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &s = batch.state;
    const GSContext &c = s.context;
    const uint64_t kind = mix(mix(mix(c.alpha, c.test), mix(c.tex0.psm | (c.tex0.tfx << 8) | (c.tex0.tcc << 12) | (s.linearFilter << 13) | (s.prim.abe << 14) | (s.prim.fst << 15) | (s.prim.type << 16),
                                                        c.frame.fbmsk)), (c.frame.fbp << 16) | (c.frame.fbw << 8) | c.frame.psm);
    static uint64_t s_kinds[64]{};
    static uint32_t s_count = 0, s_seen = 0;
    if (++s_seen == 200u)
        g_fnr3TraceHotkeyRequest.store(true);
    if (s_count >= 64u || std::find(s_kinds, s_kinds + s_count, kind) != s_kinds + s_count)
        return;
    s_kinds[s_count++] = kind;
    const GSVertex &a = batch.vertices[0], &b = batch.vertices[batch.vertexCount ? batch.vertexCount - 1u : 0u];
    std::fprintf(stderr, "[fnr3:slow] type=%u tme=%d fst=%d abe=%d lin=%d frame=%x,%u,%x mask=%x tex=%x,%u,%x tfx=%u tcc=%u cbp=%x cpsm=%x %ux%u alpha=%llx test=%llx z=%x,%d clamp=%llx "
                         "pos %.1f,%.1f-%.1f,%.1f uv %u,%u-%u,%u rgba %u,%u,%u,%u scissor %u-%u,%u-%u ofs %u,%u\n",
                 static_cast<unsigned>(s.prim.type), s.prim.tme, s.prim.fst, s.prim.abe, s.linearFilter, c.frame.fbp, c.frame.fbw, c.frame.psm, c.frame.fbmsk,
                 c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, c.tex0.tfx, c.tex0.tcc, c.tex0.cbp, c.tex0.cpsm, s.textureWidth, s.textureHeight,
                 static_cast<unsigned long long>(c.alpha), static_cast<unsigned long long>(c.test), c.zbuf.zbp, c.zbuf.zmask, static_cast<unsigned long long>(c.clamp),
                 a.x, a.y, b.x, b.y, a.u, a.v, b.u, b.v, b.r, b.g, b.b, b.a, c.scissor.x0, c.scissor.x1, c.scissor.y0, c.scissor.y1, c.xyoffset.ofx, c.xyoffset.ofy);
}

// (With the depth test off the GS does not write depth either.)
bool Fnr3GlBackend::FastSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &s = batch.state;
    const GSContext &c = s.context;
    const GSTex0Reg &tex = c.tex0;
    const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
    const bool add = s.prim.abe;
    if (s.prim.type != GS_PRIM_SPRITE || !s.prim.tme || !s.prim.fst || s.linearFilter || s.prim.fge || tex.tfx != 1u || tex.tcc == 0u ||
        (c.test & 0x4001u) != 0u || effectiveZtst(c.test) != 1u || (!c.zbuf.zmask && ((c.test >> 16) & 1u) != 0u) || (c.fba & 1u) != 0u || s.pabe || c.frame.psm != GS_PSM_CT32 ||
        !(tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4) || wms > 1u || wmt > 1u ||
        (add && !((c.alpha & 0xFFu) == 0x29u && ((c.alpha >> 32) & 0xFFu) == 0x80u)))
        return false;
    const GSVertex &v0 = batch.vertices[0], &v1 = batch.vertices[1];
    const int ofx = c.xyoffset.ofx >> 4, ofy = c.xyoffset.ofy >> 4;
    int x0 = static_cast<int>(v0.x) - ofx, y0 = static_cast<int>(v0.y) - ofy, x1 = static_cast<int>(v1.x) - ofx, y1 = static_cast<int>(v1.y) - ofy;
    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);
    const int spanX = std::max(1, x1 - x0), spanY = std::max(1, y1 - y0);
    const int left = std::max<int>(x0, c.scissor.x0), right = std::min<int>(x0 + spanX - 1, c.scissor.x1);
    const int top = std::max<int>(y0, c.scissor.y0), bottom = std::min<int>(y0 + spanY - 1, c.scissor.y1);
    if (left > right || top > bottom)
        return true;
    const float u0 = static_cast<float>(v0.u >> 4), t0 = static_cast<float>(v0.v >> 4), u1 = static_cast<float>(v1.u >> 4), t1 = static_cast<float>(v1.v >> 4);
    auto texel = [](float from, float to, int i, int span, int size, uint32_t mode)
    {
        const float at = from + (to - from) * ((static_cast<float>(i) + 0.5f) / static_cast<float>(span));
        const int fixed = std::clamp(static_cast<int>(at * 16.0f + 0.5f), 0, 0xFFFF);
        const int texelIndex = static_cast<int>(static_cast<float>(fixed) / 16.0f);
        return static_cast<uint32_t>(mode == 0u ? texelIndex & (size - 1) : std::clamp(texelIndex, 0, size - 1));
    };
    uint32_t clut[256];
    if (tex.psm != GS_PSM_CT32)
        m_cpu.ExpandCurrentClut(s, clut);
    const PageTable &src = pageTable(tex.psm);
    const PageTable &dst = pageTable(GS_PSM_CT32);
    const uint32_t srcStride = std::max(1u, std::max<uint32_t>(tex.tbw, 1u) * 64u / src.w), srcShift = tex.psm == GS_PSM_T4 ? 9u : 8u;
    const uint32_t srcMask = tex.psm == GS_PSM_T4 ? kVram * 2u - 1u : kVram - 1u;
    struct Column
    {
        uint32_t page, inPage;
    };
    std::vector<Column> columns(static_cast<size_t>(right - left + 1));
    for (int x = left; x <= right; ++x)
    {
        const uint32_t u = texel(u0, u1, x - x0, spanX, s.textureWidth, wms);
        columns[static_cast<size_t>(x - left)] = {((u / src.w) * 32u) << srcShift, u % src.w};
    }
    const uint32_t mask = c.frame.fbmsk;
    // FNR3-MEMO: every kind of these sprites. What it covers is kept in whole pages; when it does not fill them (or reads what is
    // there), their old contents are part of what went in.
    static const bool s_memo = [] { const char *e = std::getenv("PS2X_SPRITE_MEMO"); return !e || e[0] != '0'; }();
    uint64_t memoKey = 0;
    Pages memoPages;
    if (s_memo)
    {
        uint32_t w = 0, h = 0;
        for (int x = left; x <= right; ++x)
            w = std::max(w, texel(u0, u1, x - x0, spanX, s.textureWidth, wms) + 1u);
        for (int y = top; y <= bottom; ++y)
            h = std::max(h, texel(t0, t1, y - y0, spanY, s.textureHeight, wmt) + 1u);
        const uint32_t bw = std::max<uint32_t>(tex.tbw, 1u), fbw = std::max<uint32_t>(c.frame.fbw, 1u);
        const Pages sourcePages = Span(tex.tbp0, bw, tex.psm, 0u, 0u, w - 1u, h - 1u);
        memoPages = Span(c.frame.fbp * 32u, fbw, GS_PSM_CT32, static_cast<uint32_t>(left), static_cast<uint32_t>(top), static_cast<uint32_t>(right), static_cast<uint32_t>(bottom));
        const bool fills = ((left | (right + 1)) & 63) == 0 && ((top | (bottom + 1)) & 31) == 0;
        const uint32_t how[] = {tex.psm, tex.tbp0 & 31u, bw, w, h, s.textureWidth, s.textureHeight, wms, wmt, v0.u, v0.v, v1.u, v1.v,
                                static_cast<uint32_t>(x0), static_cast<uint32_t>(y0), static_cast<uint32_t>(spanX), static_cast<uint32_t>(spanY),
                                static_cast<uint32_t>(left), static_cast<uint32_t>(right), static_cast<uint32_t>(top), static_cast<uint32_t>(bottom), fbw, add ? 1u : 0u, mask,
                                (sourcePages & memoPages).any() ? ((tex.tbp0 >> 5) - c.frame.fbp) & 511u : 1024u}; // reading its own target: where matters
        memoKey = hashBytes(how, sizeof(how), 0x5EED0F5B12ull);
        const auto inOrder = [](const Pages &pages, uint32_t first, auto &&f) // counted from the first page of the picture
        {
            for (uint32_t i = 0, todo = static_cast<uint32_t>(pages.count()); todo != 0u && i < 512u; ++i)
                if (const uint32_t page = (first + i) & 511u; pages.test(page))
                {
                    f(i, page);
                    --todo;
                }
        };
        inOrder(sourcePages, tex.tbp0 >> 5, [&](uint32_t i, uint32_t page) { memoKey = mix(memoKey + i, PageHash(page)); });
        if (tex.psm != GS_PSM_CT32)
            memoKey = hashBytes(clut, tex.psm == GS_PSM_T4 ? 64u : 1024u, memoKey);
        if (add || mask || !fills)
            inOrder(memoPages, c.frame.fbp, [&](uint32_t i, uint32_t page) { memoKey = mix(memoKey + 0x1000u + i, PageHash(page)); });
        if (const auto known = g_spriteMemo.find(memoKey); known != g_spriteMemo.end() && known->second.bytes->size() == memoPages.count() * 8192u)
        {
            const std::shared_ptr<std::vector<uint8_t>> &bytes = known->second.bytes;
            size_t in = 0;
            const uint64_t *number = known->second.pages.data();
            inOrder(memoPages, c.frame.fbp, [&](uint32_t, uint32_t page)
                    {
                        if (pageHashes())
                        {
                            g_waitingPages[page] = {bytes, in};
                            g_waiting.set(page);
                        }
                        else
                            std::memcpy(m_vram + static_cast<size_t>(page) * 8192u, bytes->data() + in, 8192u);
                        in += 8192u;
                        g_pageHash[page] = *number++;
                        g_pageHashVersion[page] = m_pageVersion[page]; });
            g_spriteKnown = memoPages;
            known->second.lastUse = ++g_spriteMemoClock;
            ++g_spriteMemoHits;
            return true;
        }
    }
    const auto keepResult = [&]()
    {
        if (!s_memo)
            return;
        SpriteMemo &keep = g_spriteMemo[memoKey];
        g_spriteMemoBytes -= keep.bytes->size();
        keep.bytes = std::make_shared<std::vector<uint8_t>>(memoPages.count() * 8192u); // the old one may still be waited for
        keep.pages.clear();
        ++g_spriteMemoNew;
        uint8_t *out = keep.bytes->data();
        for (uint32_t i = 0; i < 512u; ++i)
            if (const uint32_t page = (c.frame.fbp + i) & 511u; memoPages.test(page))
            {
                std::memcpy(out, m_vram + static_cast<size_t>(page) * 8192u, 8192u);
                out += 8192u;
                g_pageHashVersion[page] = 0u;
                keep.pages.push_back(PageHash(page));
            }
        g_spriteKnown = memoPages;
        keep.lastUse = ++g_spriteMemoClock;
        g_spriteMemoBytes += keep.bytes->size();
        while (g_spriteMemo.size() > 1u && (g_spriteMemo.size() > 320u || g_spriteMemoBytes > (30u << 20))) // the longest unused go
        {
            auto oldest = g_spriteMemo.begin();
            for (auto it = g_spriteMemo.begin(); it != g_spriteMemo.end(); ++it)
                if (it->second.lastUse < oldest->second.lastUse)
                    oldest = it;
            g_spriteMemoBytes -= oldest->second.bytes->size();
            g_spriteMemo.erase(oldest);
        }
    };
    // FNR3-SIMD: whole 8x2 pixel groups, nothing drawn into its own source: first the source rows, then 16 pixels at once.
    if (((left | (right + 1)) & 7) == 0 && ((top | (bottom + 1)) & 1) == 0 && tex.psm != GS_PSM_T4)
    {
        std::vector<uint32_t> &from = m_spriteColumns;
        from.resize(static_cast<size_t>(right - left + 1));
        uint32_t w = 0, h = 0;
        bool straight = true;
        for (int x = left; x <= right; ++x)
        {
            const uint32_t u = texel(u0, u1, x - x0, spanX, s.textureWidth, wms);
            from[static_cast<size_t>(x - left)] = u;
            straight = straight && u == from[0] + static_cast<uint32_t>(x - left);
            w = std::max(w, u + 1u);
        }
        for (int y = top; y <= bottom; ++y)
            h = std::max(h, texel(t0, t1, y - y0, spanY, s.textureHeight, wmt) + 1u);
        const uint32_t bw = std::max<uint32_t>(tex.tbw, 1u), fbw = std::max<uint32_t>(c.frame.fbw, 1u);
        if ((Span(tex.tbp0, bw, tex.psm, 0u, 0u, w - 1u, h - 1u) &
             Span(c.frame.fbp * 32u, fbw, GS_PSM_CT32, static_cast<uint32_t>(left), static_cast<uint32_t>(top), static_cast<uint32_t>(right), static_cast<uint32_t>(bottom)))
                .none())
        {
            Fill(g_waiting);
            uint32_t pitch = 0;
            if (tex.psm == GS_PSM_T8)
                linearT8(m_vram, tex.tbp0, bw, w, h, m_spriteBytes, pitch);
            else
                linearCt32(m_vram, tex.tbp0, bw, w, h, m_spriteWords, pitch);
            const size_t n = from.size();
            m_spriteRows.resize(n * 2u);
            const auto fill = [&](uint32_t v, uint32_t *out) -> const uint32_t *
            {
                if (tex.psm == GS_PSM_T8)
                {
                    const uint8_t *in = m_spriteBytes.data() + static_cast<size_t>(v) * pitch;
                    if (straight)
                        for (size_t i = 0; i < n; ++i)
                            out[i] = clut[in[from[0] + i]];
                    else
                        for (size_t i = 0; i < n; ++i)
                            out[i] = clut[in[from[i]]];
                    return out;
                }
                const uint32_t *in = m_spriteWords.data() + static_cast<size_t>(v) * pitch;
                if (straight)
                    return in + from[0];
                for (size_t i = 0; i < n; ++i)
                    out[i] = in[from[i]];
                return out;
            };
            const uint32_t stride = std::max(1u, fbw * 64u / dst.w);
            const __m128i keep = _mm_set1_epi32(static_cast<int>(mask)), alphaBits = _mm_set1_epi32(static_cast<int>(0xFF000000u));
            for (int y = top; y <= bottom; y += 2)
            {
                const uint32_t va = texel(t0, t1, y - y0, spanY, s.textureHeight, wmt), vb = texel(t0, t1, y + 1 - y0, spanY, s.textureHeight, wmt);
                const uint32_t *a = fill(va, m_spriteRows.data());
                const uint32_t *b = vb == va ? a : fill(vb, m_spriteRows.data() + n);
                for (int x = left; x <= right; x += 8, a += 8, b += 8)
                {
                    const uint32_t ux = static_cast<uint32_t>(x), uy = static_cast<uint32_t>(y);
                    const uint32_t at = c.frame.fbp * 8192u + ((uy / dst.h) * stride + ux / dst.w) * 8192u + dst.at[static_cast<size_t>(uy % dst.h) * dst.w + ux % dst.w];
                    uint8_t *to = m_vram + (at & (kVram - 1u));
                    for (int i = 0; i < 4; ++i, to += 16)
                    {
                        __m128i pixel = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(a + i * 2)),
                                                           _mm_loadl_epi64(reinterpret_cast<const __m128i *>(b + i * 2)));
                        if (add || mask)
                        {
                            const __m128i old = _mm_loadu_si128(reinterpret_cast<const __m128i *>(to));
                            if (add) // per channel, saturating; alpha is the source's
                                pixel = _mm_or_si128(_mm_andnot_si128(alphaBits, _mm_adds_epu8(pixel, old)), _mm_and_si128(pixel, alphaBits));
                            pixel = _mm_or_si128(_mm_andnot_si128(keep, pixel), _mm_and_si128(keep, old));
                        }
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(to), pixel);
                    }
                }
            }
            keepResult();
            return true;
        }
    }
    ++g_spritePlain;
    Fill(g_waiting);
    std::vector<uint32_t> row(columns.size());
    for (int y = top; y <= bottom; ++y)
    {
        const uint32_t v = texel(t0, t1, y - y0, spanY, s.textureHeight, wmt);
        const uint32_t base = (tex.tbp0 + (v / src.h) * srcStride * 32u) << srcShift;
        const uint16_t *in = &src.at[(v % src.h) * src.w];
        if (tex.psm == GS_PSM_T8)
            for (size_t i = 0; i < row.size(); ++i)
                row[i] = clut[m_vram[(base + columns[i].page + in[columns[i].inPage]) & srcMask]];
        else if (tex.psm == GS_PSM_T4)
            for (size_t i = 0; i < row.size(); ++i)
            {
                const uint32_t at = (base + columns[i].page + in[columns[i].inPage]) & srcMask;
                row[i] = clut[(m_vram[at >> 1] >> ((at & 1u) * 4u)) & 15u];
            }
        else
            for (size_t i = 0; i < row.size(); ++i)
                std::memcpy(&row[i], m_vram + ((base + columns[i].page + in[columns[i].inPage]) & srcMask), 4);
        forRow(dst, GS_PSM_CT32, c.frame.fbp * 32u, std::max<uint32_t>(c.frame.fbw, 1u), static_cast<uint32_t>(y), static_cast<uint32_t>(left),
               static_cast<uint32_t>(right) + 1u, [&](uint32_t x, uint32_t at)
               {
                   uint32_t pixel = row[x - static_cast<uint32_t>(left)];
                   if (add || mask)
                   {
                       uint32_t old;
                       std::memcpy(&old, m_vram + at, 4);
                       if (add)
                       {
                           // Per channel, saturating; alpha is the source's.
                           const uint32_t rb = (pixel & 0xFF00FFu) + (old & 0xFF00FFu), g = (pixel & 0xFF00u) + (old & 0xFF00u);
                           const uint32_t over = ((rb & 0x1000100u) >> 8) * 255u, overG = ((g & 0x10000u) >> 8) * 255u;
                           pixel = ((rb | over) & 0xFF00FFu) | ((g | overG) & 0xFF00u) | (pixel & 0xFF000000u);
                       }
                       pixel = (pixel & ~mask) | (old & mask);
                   }
                   std::memcpy(m_vram + at, &pixel, 4);
               });
    }
    keepResult();
    return true;
}

GSPrimType Fnr3GlBackend::PrimKind(GSPrimType type)
{
    if (type == GS_PRIM_TRISTRIP || type == GS_PRIM_TRIFAN)
        return GS_PRIM_TRIANGLE;
    return type == GS_PRIM_LINESTRIP ? GS_PRIM_LINE : type;
}

void Fnr3GlBackend::BuildVertices(const GSDrawState &s, const GSPrimitiveBatch &batch, bool compareMode, std::vector<Vertex> &out)
{
    const uint32_t kind = PrimKind(s.prim.type);
    const float ofx = static_cast<float>(s.context.xyoffset.ofx >> 4), ofy = static_cast<float>(s.context.xyoffset.ofy >> 4);
    const uint32_t zpsm = s.context.zbuf.psm;
    const double zScale = sixteen(zpsm) ? 1.0 / 65535.0 : zpsm == GS_PSM_Z24 ? 1.0 / 16777215.0 : 1.0 / 4294967295.0;
    auto put = [&](const GSVertex &v, const GSVertex &color, float x, float y, float texS, float texT, float texQ, double z)
    {
        out.push_back({x, y, static_cast<float>(std::min(1.0, z * zScale)), texS, texT, texQ, color.r, color.g, color.b, color.a,
                              static_cast<float>(v.fog)});
    };
    const GSVertex *v = batch.vertices.data();
    // The GS draws a pixel when its integer position is inside (left and top edges included). GL tests the pixel's
    // middle, so everything moves by half a pixel; a hair less keeps edges that fall exactly on a pixel on the GS's
    // side whatever the driver's own tie rule is.
    constexpr float kNudge = 1.0f / 32.0f;
    const float shift = compareMode ? 0.0f : (0.5f - kNudge) / g_res;
    if (kind == GS_PRIM_SPRITE && !compareMode)
    {
        float x0 = v[0].x - ofx;
        const float y0 = v[0].y - ofy, x1 = v[1].x - ofx, y1 = v[1].y - ofy;
        float s0, t0, s1, t1;
        if (s.prim.fst)
        {
            s0 = v[0].u / 16.0f;
            t0 = v[0].v / 16.0f;
            s1 = v[1].u / 16.0f;
            t1 = v[1].v / 16.0f;
        }
        else
        {
            const float q0 = std::fabs(v[0].q) > 1.0e-8f ? v[0].q : 1.0f, q1 = std::fabs(v[1].q) > 1.0e-8f ? v[1].q : 1.0f;
            s0 = v[0].s / q0;
            t0 = v[0].t / q0;
            s1 = v[1].s / q1;
            t1 = v[1].t / q1;
        }
        // Undo the nudge in the texture, so 1:1 copies stay exact. With finer pictures (FNR3-RES) the pixels of one GS pixel
        // lie around the place where the GS looks, not behind it.
        const float undo = (kNudge - 0.5f) / g_res + 0.5f;
        const float ds = x1 != x0 ? (s1 - s0) / (x1 - x0) * undo : 0.0f, dt = y1 != y0 ? (t1 - t0) / (y1 - y0) * undo : 0.0f;
        // With finer pictures the first and the last pixel must not look past what the GS itself reads of a texture: a film
        // is drawn in strips, and what lies next to a strip in the texture belongs somewhere else (thin wrong lines).
        // Pictures drawn before (targets) are copied 1:1 instead, which this would blur a little.
        const auto inside = [&](float from, float to, float &c0, float &c1) -> bool
        {
            const float first = std::ceil(from), last = std::ceil(to) - 1.0f; // the GS's pixels
            const float a = from * g_res - kNudge, b = to * g_res - kNudge;
            const float fineFirst = std::ceil(a), fineLast = std::ceil(b) - 1.0f; // ours
            if (to <= from || last < first || fineLast <= fineFirst)
                return false;
            const float perPixel = (c1 - c0) / (to - from);
            const float atFirst = c0 + (first - from) * perPixel, atLast = c0 + (last - from) * perPixel;
            const float slope = (atLast - atFirst) / (fineLast - fineFirst);
            c0 = atFirst + (a - fineFirst) * slope;
            c1 = atFirst + (b - fineFirst) * slope;
            return true;
        };
        const bool strips = fine() && s.prim.tme && std::fabs(x1 - x0) <= 40.0f;
        // FNR3-SEAM: the game copies its finished picture to the screen in 20 strips and squeezes 32 pixels into 32.5: at every
        // 32nd pixel a piece of the picture is missing, which shows as faint upright lines. So across, they are copied 1:1.
        const bool screenCopy = s.prim.tme && s.prim.fst && s.context.tex0.tbw == 10u && x1 - x0 == 32.5f && s1 - s0 == 32.0f && s0 == x0 + 0.5f;
        if (screenCopy)
        {
            x0 += 0.5f;
            s0 += shift;
            s1 += shift;
        }
        else if (!strips || !inside(x0, x1, s0, s1))
        {
            s0 -= ds;
            s1 -= ds;
        }
        // FNR3-SHARP: down, the game reads between two lines (it hid the flicker of old televisions), which makes the picture soft.
        // Copied 1:1 it is sharp. PS2X_SHARP=0: as the PS2.
        static const bool s_sharp = [] { const char *e = std::getenv("PS2X_SHARP"); return !e || e[0] != '0'; }();
        if (screenCopy && s_sharp && y1 - y0 == t1 - t0)
        {
            t0 += shift;
            t1 += shift;
        }
        else if (!strips || !inside(y0, y1, t0, t1))
        {
            t0 -= dt;
            t1 -= dt;
        }
        const double z = v[1].z;
        const float px0 = x0 + shift, px1 = x1 + shift, py0 = y0 + shift, py1 = y1 + shift;
        put(v[1], v[1], px0, py0, s0, t0, 1.0f, z);
        put(v[1], v[1], px1, py0, s1, t0, 1.0f, z);
        put(v[1], v[1], px0, py1, s0, t1, 1.0f, z);
        put(v[1], v[1], px1, py0, s1, t0, 1.0f, z);
        put(v[1], v[1], px1, py1, s1, t1, 1.0f, z);
        put(v[1], v[1], px0, py1, s0, t1, 1.0f, z);
        return;
    }
    if (kind == GS_PRIM_SPRITE)
    {
        // As the CPU renderer: whole pixels and whole texels, colour and depth of the second corner.
        float x0 = static_cast<float>(static_cast<int>(v[0].x) - static_cast<int>(ofx)), y0 = static_cast<float>(static_cast<int>(v[0].y) - static_cast<int>(ofy));
        float x1 = static_cast<float>(static_cast<int>(v[1].x) - static_cast<int>(ofx)), y1 = static_cast<float>(static_cast<int>(v[1].y) - static_cast<int>(ofy));
        if (x0 > x1)
            std::swap(x0, x1);
        if (y0 > y1)
            std::swap(y0, y1);
        x1 = std::max(x1, x0 + 1.0f);
        y1 = std::max(y1, y0 + 1.0f);
        float s0, t0, s1, t1;
        if (s.prim.fst)
        {
            s0 = static_cast<float>(v[0].u >> 4);
            t0 = static_cast<float>(v[0].v >> 4);
            s1 = static_cast<float>(v[1].u >> 4);
            t1 = static_cast<float>(v[1].v >> 4);
        }
        else
        {
            const float q0 = std::fabs(v[0].q) > 1.0e-8f ? v[0].q : 1.0f, q1 = std::fabs(v[1].q) > 1.0e-8f ? v[1].q : 1.0f;
            s0 = v[0].s / q0;
            t0 = v[0].t / q0;
            s1 = v[1].s / q1;
            t1 = v[1].t / q1;
        }
        const double z = v[1].z;
        put(v[1], v[1], x0, y0, s0, t0, 1.0f, z);
        put(v[1], v[1], x1, y0, s1, t0, 1.0f, z);
        put(v[1], v[1], x0, y1, s0, t1, 1.0f, z);
        put(v[1], v[1], x1, y0, s1, t0, 1.0f, z);
        put(v[1], v[1], x1, y1, s1, t1, 1.0f, z);
        put(v[1], v[1], x0, y1, s0, t1, 1.0f, z);
        return;
    }
    if (kind == GS_PRIM_POINT)
    {
        const float x = std::floor(v[0].x - ofx), y = std::floor(v[0].y - ofy);
        const float cx[6] = {0, 1, 0, 1, 1, 0}, cy[6] = {0, 0, 1, 0, 1, 1};
        for (int i = 0; i < 6; ++i)
            put(v[0], v[0], x + cx[i], y + cy[i], v[0].s, v[0].t, v[0].q, v[0].z);
        return;
    }
    const uint32_t n = kind == GS_PRIM_LINE ? 2u : 3u;
    for (uint32_t i = 0; i < n; ++i)
    {
        const GSVertex &color = s.prim.iip ? v[i] : v[n - 1u];
        if (s.prim.fst)
            put(v[i], color, v[i].x - ofx + shift, v[i].y - ofy + shift, v[i].u / 16.0f, v[i].v / 16.0f, 1.0f, v[i].z);
        else
            put(v[i], color, v[i].x - ofx + shift, v[i].y - ofy + shift, v[i].s, v[i].t, v[i].q, v[i].z);
    }
}

void Fnr3GlBackend::FlushDraws()
{
    if (!m_hasState)
        return;
    repaints = Repaints(m_state, m_vertices.data(), m_vertices.size());
    DrawVertices(m_state, UploadVertices(m_vertices.data(), m_vertices.size()), m_vertices.size());
    m_vertices.clear();
    m_hasState = false;
}

// FNR3-STORAGE
void Fnr3GlBackend::KeepVerticesMapped()
{
    keepVerticesMapped = false;
    const auto *names = reinterpret_cast<const char *>(gl.GetString(0x1F03)); // GL_EXTENSIONS
    using Storage = void(FNR3_GLAPI *)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);
    const auto storage = reinterpret_cast<Storage>(m_getProc("glBufferStorageEXT"));
    if (!names || !std::strstr(names, "GL_EXT_buffer_storage") || !storage)
    {
        std::fprintf(stderr, "[fnr3:gl] vertex buffers: mapped for every write\n");
        return;
    }
    constexpr GLbitfield kFlags = GL_MAP_WRITE_BIT | 0x0040u | 0x0080u; // persistent, coherent
    GLuint fresh[kBuffers]{};
    gl.GenBuffers(kBuffers, fresh);
    bool good = true;
    for (int i = 0; i < kBuffers && good; ++i)
    {
        gl.BindBuffer(GL_ARRAY_BUFFER, fresh[i]);
        storage(GL_ARRAY_BUFFER, kVboBytes, nullptr, kFlags);
        m_vboPlace[i] = static_cast<uint8_t *>(gl.MapBufferRange(GL_ARRAY_BUFFER, 0, kVboBytes, kFlags));
        good = m_vboPlace[i] != nullptr;
    }
    std::fprintf(stderr, "[fnr3:gl] vertex buffers: %s\n", good ? "always mapped" : "mapped for every write");
    if (!good)
        return;
    for (int i = 0; i < kBuffers; ++i)
    {
        gl.BindBuffer(GL_ARRAY_BUFFER, m_vbo[i]);
        gl.BufferData(GL_ARRAY_BUFFER, 16, nullptr, GL_STREAM_DRAW);
        m_vbo[i] = fresh[i];
        if (m_vboDone[i])
            gl.DeleteSync(m_vboDone[i]);
        m_vboDone[i] = nullptr;
    }
    m_vboOffset = 0;
    m_vboFresh = true;
}

uint32_t Fnr3GlBackend::UploadVertices(const Vertex *vertices, size_t count)
{
    const size_t bytes = count * sizeof(Vertex);
    if (bytes > kVboBytes)
        return 0u;
    if (keepVerticesMapped)
        KeepVerticesMapped();
    const bool kept = m_vboPlace[kBuffers - 1] != nullptr;
    if (m_vboFresh || m_vboOffset + bytes > kVboBytes)
    {
        // A buffer the GPU has finished with is used again as it is: a new one costs its memory being set up again,
        // which took most of the time of this function on the phone.
        if (m_vboOffset != 0u && !m_vboDone[m_vboIndex])
            m_vboDone[m_vboIndex] = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        m_vboIndex = (m_vboIndex + 1) % kBuffers;
        bool idle = false;
        if (GLsync &done = m_vboDone[m_vboIndex]; done)
        {
            GLenum state = gl.ClientWaitSync(done, 0, 0u);
            for (int i = 0; kept && state == 0x911Bu && i < 20; ++i) // timed out: this buffer cannot be replaced, only waited for
                state = gl.ClientWaitSync(done, 1u, 100000000u);
            idle = state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED;
            gl.DeleteSync(done);
            done = nullptr;
        }
        m_vboOffset = 0;
        m_vboFresh = false;
        gl.BindBuffer(GL_ARRAY_BUFFER, m_vbo[m_vboIndex]);
        if (!idle && !kept)
            gl.BufferData(GL_ARRAY_BUFFER, kVboBytes, nullptr, GL_STREAM_DRAW); // a fresh buffer: the GPU may still read the old one
        gl.VertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(offsetof(Vertex, x)));
        gl.VertexAttribPointer(1, 3, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(offsetof(Vertex, s)));
        gl.VertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, sizeof(Vertex), reinterpret_cast<const void *>(offsetof(Vertex, r)));
        gl.VertexAttribPointer(3, 1, GL_FLOAT, 0, sizeof(Vertex), reinterpret_cast<const void *>(offsetof(Vertex, fog)));
    }
    stats.vertices += count;
    void *place = nullptr;
    if (kept)
        std::memcpy(m_vboPlace[m_vboIndex] + m_vboOffset, vertices, bytes);
    else if (bytes && mapVertices) // nothing on the way to the GPU uses this part of the buffer, so nobody has to wait
        place = gl.MapBufferRange(GL_ARRAY_BUFFER, static_cast<GLintptr>(m_vboOffset), static_cast<GLsizeiptr>(bytes),
                                  GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
    if (place)
    {
        std::memcpy(place, vertices, bytes);
        gl.UnmapBuffer(GL_ARRAY_BUFFER);
    }
    else if (bytes && !kept)
        gl.BufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(m_vboOffset), static_cast<GLsizeiptr>(bytes), vertices);
    const uint32_t first = static_cast<uint32_t>(m_vboOffset / sizeof(Vertex));
    m_vboOffset += bytes;
    return first;
}

bool Fnr3GlBackend::Repaints(const GSDrawState &s, const Vertex *v, size_t count)
{
    const GSContext &c = s.context;
    if (s.prim.type != GS_PRIM_SPRITE || s.prim.tme || s.prim.abe || s.prim.fge || count == 0u || count > 6u * 64u || count % 6u != 0u ||
        c.frame.fbmsk != 0u || (c.test & 0x4001u) != 0u || effectiveZtst(c.test) != 1u)
        return false;
    const PageTable &page = pageTable(c.frame.psm);
    const uint32_t right = c.scissor.x1 + 1u, bottom = c.scissor.y1 + 1u;
    if (c.scissor.x0 % page.w != 0u || c.scissor.y0 % page.h != 0u || right % page.w != 0u || bottom % page.h != 0u)
        return false;
    // Side by side from left to right, each from top to bottom.
    float at = static_cast<float>(c.scissor.x0) + 0.5f;
    for (size_t i = 0; i < count; i += 6u)
    {
        const Vertex &a = v[i], &b = v[i + 4u];
        if (a.x > at || b.x < a.x || a.y > static_cast<float>(c.scissor.y0) + 0.5f || b.y < static_cast<float>(bottom))
            return false;
        at = std::max(at, b.x);
    }
    return at >= static_cast<float>(right);
}

void Fnr3GlBackend::DrawVertices(const GSDrawState &s, uint32_t firstVertex, size_t vertexCount)
{
    const bool anew = std::exchange(repaints, false);
    if (vertexCount == 0u)
        return;
    const GSContext &c = s.context;
    if (c.scissor.x1 < c.scissor.x0 || c.scissor.y1 < c.scissor.y0)
        return;
    const uint32_t width = c.frame.fbw * 64u;
    const uint32_t sx1 = std::min<uint32_t>(c.scissor.x1, width - 1u), sy1 = std::min<uint32_t>(c.scissor.y1, kTargetHeight - 1u);
    if (c.scissor.x0 > sx1 || c.scissor.y0 > sy1)
        return;
    const uint32_t ztst = effectiveZtst(c.test);
    if (ztst == 0u)
        return;
    const bool ate = (c.test & 1u) != 0u;
    const uint32_t atst = ate ? static_cast<uint32_t>((c.test >> 1) & 7u) : 1u;
    const uint32_t afail = static_cast<uint32_t>((c.test >> 12) & 3u);
    const bool date = ((c.test >> 14) & 1u) != 0u && c.frame.psm != GS_PSM_CT24;
    if (s.pabe && s.prim.abe)
        Warn("PABE", s);

    Target &target = GetTarget(c.frame);
    const Pages pages = Span(c.frame.fbp * 32u, c.frame.fbw, c.frame.psm, c.scissor.x0, c.scissor.y0, sx1, sy1);
    for (auto &t : m_targets)
        if (t.get() != &target && (t->owned & pages).any())
        {
            if (anew)
                t->owned &= ~pages; // nobody can see it any more
            else
                ReadBack(*t);
        }
    if (const Pages missing = pages & ~target.valid; missing.any() && !anew)
        LoadFromVram(target, missing);
    const bool needsDepth = ztst >= 2u || !c.zbuf.zmask;
    Depth *depth = needsDepth ? &GetDepth(c.zbuf, c.frame.fbw) : nullptr;
    Bound bound;
    if (s.prim.tme)
        bound = BindTexture(s, target);
    for (auto &t : m_targets)
        if (t.get() != &target)
            t->valid &= ~pages;
    target.valid |= pages;
    target.owned |= pages;
    target.lastDraw = m_nextVersion + 1u;
    const uint64_t version = ++m_nextVersion;
    Fill(pages);
    forPages(pages, [&](uint32_t p) { m_pageVersion[p] = version; });

    if (date)
    {
        // Pixels are drawn only where the picture's alpha has (or lacks) its top bit: read from a copy.
        const GLuint kept = static_cast<GLuint>(m_slots[kSlotTexture]);
        CopyPicture(target);
        gl.ActiveTexture(GL_TEXTURE0 + 1u);
        gl.BindTexture(GL_TEXTURE_2D, m_copyTex);
        gl.ActiveTexture(GL_TEXTURE0);
        if (s.prim.tme)
            BindTex(kept);
    }
    BindForDrawing(target, depth);
    if (Changed(kSlotViewport, width))
        gl.Viewport(0, 0, fpx(width), fpx(kTargetHeight));
    if (Changed(kSlotScissor, (static_cast<uint64_t>(c.scissor.x0) << 48) | (static_cast<uint64_t>(c.scissor.y0) << 32) | (sx1 << 16) | sy1))
        gl.Scissor(fpx(c.scissor.x0), fpx(c.scissor.y0), fpx(sx1 + 1u) - fpx(c.scissor.x0), fpx(sy1 + 1u) - fpx(c.scissor.y0));
    if (Changed(kSlotDepthFunc, ztst))
        gl.DepthFunc(ztst == 1u ? GL_ALWAYS : ztst == 2u ? GL_GEQUAL : GL_GREATER);

    uint32_t key = 0;
    if (s.prim.tme)
    {
        key |= kTme | (static_cast<uint32_t>(c.tex0.tfx) << kTfxShift) | (c.tex0.tcc ? static_cast<uint32_t>(kTcc) : 0u);
        const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
        const bool manual = wms >= 2u || wmt >= 2u || (bound.fromTarget && (wms == 0u || wmt == 0u));
        if (manual)
            key |= kManual | (s.linearFilter ? static_cast<uint32_t>(kManualLinear) : 0u);
        if (bound.fromTarget)
            key |= kTargetTexture;
        SetSampler(s, manual);
    }
    if (s.prim.fge)
        key |= kFge;
    if (date)
        key |= kDate | (((c.test >> 15) & 1u) ? static_cast<uint32_t>(kDatm) : 0u);
    const bool fba = (c.fba & 1u) != 0u;

    // Colour = (A - B) * C + D as factors of the source and of the picture.
    bool blend = false, alphaIsFactor = false;
    float srcScale = 128.0f;
    if (s.prim.abe)
    {
        const uint32_t a = c.alpha & 3u, b = (c.alpha >> 2) & 3u, cc = (c.alpha >> 4) & 3u, d = (c.alpha >> 6) & 3u;
        const float fix = static_cast<float>((c.alpha >> 32) & 255u);
        const int cs = (a == 0u ? 1 : 0) - (b == 0u ? 1 : 0), cd = (a == 1u ? 1 : 0) - (b == 1u ? 1 : 0);
        const bool dSrc = d == 0u, dDst = d == 1u;
        const GLenum fC = cc == 0u ? GL_SRC_ALPHA : cc == 1u ? GL_DST_ALPHA : GL_CONSTANT_ALPHA;
        const GLenum fInv = cc == 0u ? GL_ONE_MINUS_SRC_ALPHA : cc == 1u ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_CONSTANT_ALPHA;
        if (cc >= 2u && Changed(kSlotBlendColor, static_cast<uint64_t>(fix)))
            gl.BlendColor(0.0f, 0.0f, 0.0f, std::min(1.0f, fix / 128.0f));
        GLenum fs = GL_ZERO, fd = GL_ZERO, eq = GL_FUNC_ADD;
        uint32_t mul = 0;
        if (cs != 0 && !dSrc)
        {
            if (cc == 1u)
                fs = fC;
            else
            {
                mul = cc == 0u ? 1u : 2u; // scaled in the shader: exact, and factors above 1 work
                srcScale = fix;
                fs = GL_ONE;
            }
        }
        else if (dSrc)
            fs = cs == 0 ? GL_ONE : cs < 0 ? fInv : GL_ONE; // Cs * (1 + C) is drawn as Cs
        if (dDst)
            fd = cd == 0 ? GL_ONE : cd < 0 ? fInv : GL_ONE;
        else if (cd != 0)
            fd = fC;
        if (cs < 0 && !dSrc)
            eq = GL_FUNC_REVERSE_SUBTRACT;
        else if (cd < 0 && !dDst)
            eq = GL_FUNC_SUBTRACT;
        if ((dSrc && cs > 0) || (dDst && cd > 0))
            Warn("blend factor above 1", s);
        alphaIsFactor = cc == 0u && (fs == GL_SRC_ALPHA || fs == GL_ONE_MINUS_SRC_ALPHA || fd == GL_SRC_ALPHA || fd == GL_ONE_MINUS_SRC_ALPHA);
        key |= mul << kSrcMulShift;
        blend = true;
        // FBA sets the stored alpha's top bit; when the shader's alpha is needed as the factor, blending adds it.
        const GLenum alphaFactor = fba && alphaIsFactor ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO;
        if (Changed(kSlotBlendFunc, (static_cast<uint64_t>(fs) << 40) | (static_cast<uint64_t>(fd) << 20) | alphaFactor))
            gl.BlendFuncSeparate(fs, fd, GL_ONE, alphaFactor);
        if (Changed(kSlotBlendEq, eq))
            gl.BlendEquationSeparate(eq, GL_FUNC_ADD);
    }
    if (Changed(kSlotBlend, blend))
        blend ? gl.Enable(GL_BLEND) : gl.Disable(GL_BLEND);
    if (fba && !alphaIsFactor)
        key |= kFbaOut;

    bool mask[4];
    for (int i = 0; i < 4; ++i)
    {
        const uint32_t m = (c.frame.fbmsk >> (i * 8)) & 255u;
        mask[i] = m != 255u;
        if (m != 0u && m != 255u)
            Warn("partial colour mask", s);
    }
    if (c.frame.psm == GS_PSM_CT24)
        mask[3] = false;

    auto draw = [&](uint32_t programKey, bool rgb, bool alpha, bool z)
    {
        Program &p = GetProgram(programKey);
        if (Changed(kSlotProgram, p.id))
            gl.UseProgram(p.id);
        auto set4 = [&](GLint loc, float *kept, float x, float y, float z4, float w)
        {
            if (loc < 0 || (kept[0] == x && kept[1] == y && kept[2] == z4 && kept[3] == w))
                return;
            kept[0] = x;
            kept[1] = y;
            kept[2] = z4;
            kept[3] = w;
            gl.Uniform4f(loc, x, y, z4, w);
        };
        set4(p.scale, p.kept[0], 2.0f / static_cast<float>(width), 2.0f / static_cast<float>(kTargetHeight), -1.0f, -1.0f);
        const bool fst = s.prim.fst;
        set4(p.texSize, p.kept[1], fst ? 1.0f : static_cast<float>(s.textureWidth), fst ? 1.0f : static_cast<float>(s.textureHeight),
             1.0f / static_cast<float>(bound.w), 1.0f / static_cast<float>(bound.h));
        set4(p.fogColor, p.kept[2], s.fogR, s.fogG, s.fogB, 0.0f);
        const float aref = static_cast<float>((c.test >> 4) & 255u);
        if (p.aref >= 0 && p.kept[3][0] != aref)
            gl.Uniform1f(p.aref, p.kept[3][0] = aref);
        if (p.srcScale >= 0 && p.kept[3][1] != srcScale)
            gl.Uniform1f(p.srcScale, p.kept[3][1] = srcScale);
        if (p.region >= 0)
            gl.Uniform4i(p.region, static_cast<GLint>((c.clamp >> 4) & 0x3FFu), static_cast<GLint>((c.clamp >> 24) & 0x3FFu),
                         static_cast<GLint>((c.clamp >> 14) & 0x3FFu), static_cast<GLint>((c.clamp >> 34) & 0x3FFu));
        if (p.wrap >= 0)
            gl.Uniform4i(p.wrap, static_cast<GLint>(c.clamp & 3u), static_cast<GLint>((c.clamp >> 2) & 3u), s.textureWidth, s.textureHeight);
        const uint32_t colors = (rgb && mask[0] ? 1u : 0u) | (rgb && mask[1] ? 2u : 0u) | (rgb && mask[2] ? 4u : 0u) | (alpha && mask[3] ? 8u : 0u);
        if (Changed(kSlotColorMask, colors))
            gl.ColorMask(colors & 1u, (colors >> 1) & 1u, (colors >> 2) & 1u, (colors >> 3) & 1u);
        if (Changed(kSlotDepthMask, z && !c.zbuf.zmask))
            gl.DepthMask(z && !c.zbuf.zmask);
        gl.DrawArrays(s.prim.type == GS_PRIM_LINE ? GL_LINES : GL_TRIANGLES, static_cast<GLint>(firstVertex), static_cast<GLsizei>(vertexCount));
        ++stats.gpuDraws;
    };
    if (Changed(kSlotDepthTest, depth != nullptr))
        depth ? gl.Enable(GL_DEPTH_TEST) : gl.Disable(GL_DEPTH_TEST);
    if (atst != 0u)
        draw(key | (atst << kAtstShift), true, true, true);
    if (atst != 1u && afail != 0u)
    {
        // What a failing pixel still writes: 1 colour only, 2 depth only, 3 colour without alpha.
        const uint32_t inverse = key | (atst << kAtstShift) | kAlphaInverse;
        draw(inverse, afail != 2u, afail == 1u, afail == 2u);
    }
}

bool Fnr3GlBackend::Changed(int slot, uint64_t value)
{
    if (m_slots[slot] == value)
        return false;
    m_slots[slot] = value;
    return true;
}

void Fnr3GlBackend::BindTex(GLuint id)
{
    if (Changed(kSlotTexture, id))
        gl.BindTexture(GL_TEXTURE_2D, id);
}

void Fnr3GlBackend::SetSampler(const GSDrawState &s, bool manual)
{
    // FNR3-FILM: this game draws its films in strips of 16 x 512 texels, each a texture of its own that repeats. With the
    // smooth filter the edge of a strip mixes with its own other edge: thin wrong lines, 21 pixels apart. So these do not repeat.
    const GSTex0Reg &tex = s.context.tex0;
    const uint64_t clamp = tex.tw == 4u && tex.th == 9u && tex.tbw == 1u && tex.psm == GS_PSM_CT32 ? 5u : s.context.clamp;
    // Filter and wrap belong to the texture object; most textures always use the same ones.
    const uint32_t look = 1u + (s.linearFilter ? 1u : 0u) + (manual ? 2u : 0u) + (static_cast<uint32_t>(clamp & 15u) << 2);
    uint32_t &kept = m_samplers[static_cast<GLuint>(m_slots[kSlotTexture])];
    if (kept == look)
        return;
    kept = look;
    const GLint filter = s.linearFilter && !manual ? GL_LINEAR : GL_NEAREST;
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (clamp & 3u) == 0u && !manual ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, ((clamp >> 2) & 3u) == 0u && !manual ? GL_REPEAT : GL_CLAMP_TO_EDGE);
}

// ---- everything else goes to local memory --------------------------------------------------------------

void Fnr3GlBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    FlushDraws();
    m_vram = vram;
    g_waiting.reset();
    m_vramSize = vramSize;
    m_cpu.Initialize(vram, vramSize);
    for (auto &t : m_targets)
    {
        t->owned.reset();
        t->valid.reset();
    }
    m_pageVersion.fill(++m_nextVersion);
}

void Fnr3GlBackend::Reset()
{
    FlushDraws();
    m_palette = {};
    Fill(g_waiting);
    m_cpu.Reset();
}

void Fnr3GlBackend::ResolveClut()
{
    if (!m_palette.waits)
        return;
    m_palette.waits = false;
    m_cpu.LoadClut(m_palette.tex0, m_palette.texclut);
}

void Fnr3GlBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!indexed8(tex0.psm) && !indexed4(tex0.psm))
        return;
    if (tex0.cld == 0u || tex0.cld > 5u)
        return;
    FlushDraws();
    // FNR3-LAZY
    const uint32_t page = (tex0.cbp >> 5) & 511u;
    if (g_waiting.test(page))
        Fill(g_waiting);
    if (lazyClut && tex0.cld == 1u && indexed8(tex0.psm) && tex0.cpsm == GS_PSM_CT32 && tex0.csm == 0u && (tex0.csa & 15u) == 0u && (tex0.cbp & 31u) <= 28u &&
        std::none_of(m_targets.begin(), m_targets.end(), [page](const auto &t) { return t->owned.test(page); }))
    {
        m_palette.waits = m_palette.plain = true; // a load that still waited is replaced as a whole
        m_palette.tex0 = tex0;
        m_palette.texclut = texclut;
        m_palette.version = m_pageVersion[page];
        if (m_paletteHashes.empty())
            m_paletteHashes.resize(16384u);
        const PaletteHash &seen = m_paletteHashes[tex0.cbp & 16383u];
        m_palette.known = seen.version == m_palette.version;
        m_palette.hash = seen.hash;
        return;
    }
    ResolveClut();
    m_palette.plain = m_palette.known = false;
    const uint32_t bw = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
    CpuWillRead(Span(tex0.cbp, bw, tex0.cpsm, 0u, 0u, tex0.csm == 0u ? 15u : (texclut.cou << 4u) + 255u, tex0.csm == 0u ? 15u : texclut.cov));
    m_cpu.LoadClut(tex0, texclut);
}

void Fnr3GlBackend::BeginTransfer(const GSTransferCommand &command)
{
    FlushDraws();
    if (command.direction == 1u || command.direction == 2u)
        CpuWillRead(TransferPages(command, true));
    m_uploadPages = command.direction == 0u ? TransferPages(command, false) : Pages{};
    if (command.direction == 0u || command.direction == 2u)
    {
        const auto &b = command.bitbltbuf;
        Pages whole;
        if (command.direction == 0u && command.trxreg.rrw != 0u && command.trxreg.rrh != 0u)
            whole = WholePages(b.dbp, std::max<uint32_t>(1u, b.dbw), b.dpsm, command.trxpos.dsax, command.trxpos.dsay,
                               command.trxpos.dsax + command.trxreg.rrw - 1u, command.trxpos.dsay + command.trxreg.rrh - 1u);
        CpuWrote(TransferPages(command, false), whole);
    }
    m_cpu.BeginTransfer(command);
}

void Fnr3GlBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    FlushDraws();
    if (m_uploadPages.any())
        CpuWrote(m_uploadPages);
    m_cpu.UploadImage(data, sizeBytes);
}

void Fnr3GlBackend::Flush()
{
    FlushDraws();
    m_cpu.Flush();
}

void Fnr3GlBackend::TextureFlush() { m_cpu.TextureFlush(); }

void Fnr3GlBackend::Sync(GSSyncReason reason)
{
    FlushDraws();
    Fill(g_waiting);
    m_cpu.Sync(reason);
}

bool Fnr3GlBackend::ReadTarget(uint32_t fbp, uint32_t width, uint32_t height, std::vector<uint32_t> &rgba)
{
    FlushDraws();
    for (auto &t : m_targets)
    {
        if (t->fbp != fbp || t->owned.none())
            continue;
        BindTarget(*t, nullptr);
        rgba.resize(static_cast<size_t>(width) * height);
        if (fine())
        {
            shrink(gl, t->fbos[0], t->fbw * 64u);
            m_slots[kSlotFbo] = m_slots[kSlotTexture] = ~0ull;
        }
        gl.ReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        return true;
    }
    return false;
}

PresentationFrame Fnr3GlBackend::Present(const GSPresentationRequest &request)
{
    FlushDraws();
    CpuWillRead(Pages{}.set());
    return m_cpu.Present(request);
}

void Fnr3GlBackend::EndFrame()
{
    ++m_frame;
    if (m_textureUses.size() > 20000u)
        m_textureUses.clear();
    if (m_cachedTexels <= kMaxCachedTexels)
        return;
    for (auto it = m_textureCache.begin(); it != m_textureCache.end();)
    {
        if (it->second.lastUse + 3u < m_frame)
        {
            m_cachedTexels -= it->second.texels;
            m_samplers.erase(it->second.tex);
            m_slots[kSlotTexture] = ~0ull;
            gl.DeleteTextures(1, &it->second.tex);
            it = m_textureCache.erase(it);
        }
        else
            ++it;
    }
}

Fnr3GlBackend::Target *Fnr3GlBackend::FindPicture(uint32_t fbp, uint32_t fbw)
{
    for (auto &t : m_targets)
        if (t->fbp == fbp && t->fbw == fbw && t->owned.any())
            return t.get();
    return nullptr;
}

void Fnr3GlBackend::TakePicture(int index, PresentationFrame &out)
{
    PendingPicture &p = m_pictures[index];
    if (!p.pending)
        return;
    p.pending = false;
    constexpr uint32_t kWidth = 640u, kHeight = 512u; // the layout GS::copyLatchedHostPresentationFrame expects
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, p.pbo);
    const size_t row = static_cast<size_t>(p.width) * 4u;
    if (const void *data = gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(row * p.height), GL_MAP_READ_BIT))
    {
        out.pixels.resize(static_cast<size_t>(kWidth) * kHeight * 4u);
        const uint32_t *src = static_cast<const uint32_t *>(data);
        for (uint32_t y = 0; y < p.height; ++y)
        {
            uint32_t *dst = reinterpret_cast<uint32_t *>(out.pixels.data()) + static_cast<size_t>(y) * kWidth;
            for (uint32_t x = 0; x < p.width; ++x)
                dst[x] = src[static_cast<size_t>(y) * p.width + x] | 0xFF000000u;
        }
        out.width = p.width;
        out.height = p.height;
        out.displayFbp = out.sourceFbp = p.fbp;
        out.usedPreferred = false;
        gl.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

// FNR3-SHARE
void Fnr3GlBackend::SharePicture(Target &t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t tick)
{
    int index = 0;
    {
        std::lock_guard<std::mutex> lock(m_sharedMutex);
        if (m_sharedWaiting.size() >= 3u) // nobody takes them (window minimised)
            m_sharedWaiting.pop_front();
        do
            m_sharedNext = (m_sharedNext + 1) % kShared;
        while (m_sharedNext == m_sharedHeld || m_sharedNext == m_sharedBefore || std::find(m_sharedWaiting.begin(), m_sharedWaiting.end(), m_sharedNext) != m_sharedWaiting.end());
        index = m_sharedNext;
    }
    SharedPicture &p = m_shared[index];
    if (!p.tex)
    {
        gl.GenTextures(1, &p.tex);
        gl.ActiveTexture(GL_TEXTURE0);
        BindTex(p.tex);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fpx(640u), fpx(512u), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.GenFramebuffers(1, &m_sharedFbo[index]);
        gl.BindFramebuffer(GL_FRAMEBUFFER, m_sharedFbo[index]);
        m_slots[kSlotFbo] = ~0ull;
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p.tex, 0);
    }
    if (p.ready)
        gl.DeleteSync(p.ready);
    BindTarget(t, nullptr);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, m_sharedFbo[index]);
    gl.Disable(GL_SCISSOR_TEST);
    gl.BlitFramebuffer(fpx(x), fpx(y), fpx(x) + fpx(w), fpx(y) + fpx(h), 0, 0, fpx(w), fpx(h), GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.Enable(GL_SCISSOR_TEST);
    m_slots[kSlotFbo] = ~0ull;
    const GLsync ready = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    gl.Flush();
    std::lock_guard<std::mutex> lock(m_sharedMutex);
    p.w = static_cast<uint32_t>(fpx(w));
    p.h = static_cast<uint32_t>(fpx(h));
    p.ready = ready;
    static uint64_t s_serial = 0; // under the lock
    p.serial = ++s_serial;
    p.tick = tick;
    m_sharedWaiting.push_back(index);
    m_sharedValid = true;
}

// FNR3-EVEN: the game's clock and the screen's clock are two clocks. Showing simply the newest picture went wrong whenever the two came
// close to each other: a picture that was a hair late stayed twice as long and the next one was never seen, several times a second for
// a while. Now the pictures wait in line, and each one stays for as many vblanks as the game gave it. After the first late picture one
// is always in reserve, so small delays no longer show. PS2X_EVEN=0: as before.
Fnr3GlBackend::SharedPicture Fnr3GlBackend::AcquireShared(double now, double refresh)
{
    static const bool s_even = [] { const char *e = std::getenv("PS2X_EVEN"); return !e || e[0] != '0'; }();
    std::lock_guard<std::mutex> lock(m_sharedMutex);
    if (!m_sharedValid)
        return {};
    const auto take = [&]()
    {
        m_sharedBefore = m_sharedHeld;
        m_sharedHeld = m_sharedWaiting.front();
        m_sharedWaiting.pop_front();
        m_sharedShownAt = now;
    };
    if (m_sharedWaiting.empty())
        return m_sharedHeld >= 0 ? m_shared[m_sharedHeld] : SharedPicture{};
    if (!s_even || m_sharedHeld < 0)
    {
        while (m_sharedWaiting.size() > 1u)
            m_sharedWaiting.pop_front();
        take();
        return m_shared[m_sharedHeld];
    }
    const uint64_t from = m_shared[m_sharedHeld].tick, to = m_shared[m_sharedWaiting.front()].tick;
    const double vblanks = to > from ? static_cast<double>(std::min<uint64_t>(to - from, 4u)) : 1.0;
    double due = m_sharedShownAt + vblanks * (1000.0 / 60.0) - refresh * 0.5;
    if (vblanks > 1.0 && m_sharedWaiting.size() >= 2u) // too far behind: this one leaves a refresh earlier
        due -= refresh;
    if (now >= due)
    {
        take();
        if (m_sharedWaiting.size() >= 2u && vblanks <= 1.0) // the same at full speed: one is left out
            take();
    }
    return m_shared[m_sharedHeld];
}

void Fnr3GlBackend::CaptureDisplay(const GSPresentationRequest &display, PresentationFrame &out)
{
    FlushDraws();
    EndFrame();
    const bool one = (display.pmode & 1u) != 0u, two = (display.pmode & 2u) != 0u;
    if (!one && !two)
        return;
    const uint64_t dispfb = one ? display.dispfb1 : display.dispfb2, disp = one ? display.display1 : display.display2;
    const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu), fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
    const uint32_t ox = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu), oy = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
    uint32_t w = (static_cast<uint32_t>((disp >> 32) & 0xFFFu) + 1u) / (static_cast<uint32_t>((disp >> 23) & 15u) + 1u);
    uint32_t h = static_cast<uint32_t>((disp >> 44) & 0x7FFu) + 1u;
    if (w < 64u || h < 64u)
    {
        w = 640u;
        h = 448u;
    }
    w = std::min(w, 640u);
    h = std::min(h, 512u);
    Target *t = one != two ? FindPicture(fbp, fbw) : nullptr;
    if (!t || ox + w > t->fbw * 64u || oy + h > kTargetHeight)
    {
        // Two circuits, or a picture that is (partly) in local memory: composed there.
        m_pictures[0].pending = m_pictures[1].pending = false;
        m_shownTarget = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_sharedMutex);
            m_sharedValid = false;
            m_sharedWaiting.clear();
        }
        PresentationFrame frame = Present(display);
        if (frame)
            out = std::move(frame);
        ++stats.cpuPictures;
        return;
    }
    const Pages shown = Span(t->fbp * 32u, t->fbw, t->psm, ox, oy, ox + w - 1u, oy + h - 1u);
    if (const Pages missing = shown & ~t->valid; missing.any())
    {
        CpuWillRead(missing);
        LoadFromVram(*t, missing);
        t->valid |= missing;
    }
    if (t == m_shownTarget && t->lastDraw == m_shownDraw)
    {
        // Nothing was drawn into it since the last vblank: only hand over what is still on its way.
        if (!sharePictures)
            TakePicture(m_nextPicture ^ 1, out);
        return;
    }
    m_shownTarget = t;
    m_shownDraw = t->lastDraw;
    const double t0 = nowMs();
    if (sharePictures)
    {
        SharePicture(*t, ox, oy, w, h, display.vsyncTick);
        stats.readMs += nowMs() - t0;
        return;
    }
    PendingPicture &p = m_pictures[m_nextPicture];
    if (!p.pbo)
    {
        gl.GenBuffers(1, &p.pbo);
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, p.pbo);
        gl.BufferData(GL_PIXEL_PACK_BUFFER, 640 * 512 * 4, nullptr, GL_STREAM_READ);
    }
    BindTarget(*t, nullptr);
    if (fine())
    {
        shrink(gl, t->fbos[0], t->fbw * 64u);
        m_slots[kSlotFbo] = m_slots[kSlotTexture] = ~0ull;
    }
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, p.pbo);
    gl.ReadPixels(static_cast<GLint>(ox), static_cast<GLint>(oy), static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    gl.Flush();
    p.pending = true;
    p.width = w;
    p.height = h;
    p.fbp = fbp;
    m_nextPicture ^= 1;
    const double t1 = nowMs();
    stats.readMs += t1 - t0;
    TakePicture(m_nextPicture, out); // the picture of the previous vblank
    stats.takeMs += nowMs() - t1;
}

bool Fnr3GlBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    FlushDraws();
    CpuWrote(Span(context.frame.fbp * 32u, std::max<uint32_t>(context.frame.fbw, 1u), context.frame.psm, context.scissor.x0, context.scissor.y0,
                  std::max(context.scissor.x0, context.scissor.x1), std::max(context.scissor.y0, context.scissor.y1)));
    return m_cpu.ClearFramebuffer(context, rgba);
}

uint32_t Fnr3GlBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    Fill(g_waiting);
    return m_cpu.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t Fnr3GlBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    auto *self = const_cast<Fnr3GlBackend *>(this);
    self->FlushDraws();
    self->CpuWillRead(Span(base, std::max(bw, 1u), psm, x, y, x, y));
    return m_cpu.ReadVram(psm, base, bw, x, y);
}

void Fnr3GlBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    FlushDraws();
    CpuWrote(Span(base, std::max(bw, 1u), psm, x, y, x, y));
    m_cpu.WriteVram(psm, base, bw, x, y, value);
}

void Fnr3GlBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    auto *self = const_cast<Fnr3GlBackend *>(this);
    self->FlushDraws();
    self->CpuWillRead(Pages{}.set());
    m_cpu.SnapshotVram(out);
}

GSTransferSnapshot Fnr3GlBackend::GetTransferSnapshot() const { return m_cpu.GetTransferSnapshot(); }

// ---- its own thread ------------------------------------------------------------------------------------

namespace
{
    constexpr size_t kChunkVertices = 12000u;
    constexpr size_t kChunkCommands = 256u;
    constexpr size_t kMaxQueuedChunks = 48u;
    constexpr uint32_t kMaxQueuedPictures = 2u; // the game may run this many pictures ahead of the GL thread
}

void Fnr3GlThread::Chunk::clear()
{
    commands.clear();
    vertices.clear();
    states.clear();
    primitives.clear();
    setups.clear();
    contexts.clear();
    displays.clear();
    calls.clear();
    bytes.clear();
}

static Fnr3GlThread *g_fnr3GlThread = nullptr;

Fnr3GlThread::Fnr3GlThread(std::function<void(bool)> makeCurrent, Api::GetProc getProc, bool gles, const GSRegisters *regs)
    : m_makeCurrent(std::move(makeCurrent)), m_getProc(getProc), m_gles(gles), m_regs(regs), m_open(std::make_unique<Chunk>())
{
    m_lastTick = regs ? regs->vsyncTick.load(std::memory_order_acquire) : 0u;
    g_fnr3GlThread = this;
    m_thread = std::thread([this]() { Loop(); });
    std::unique_lock<std::mutex> lock(m_mutex);
    m_progress.wait(lock, [this]() { return m_started; });
}

Fnr3GlThread::~Fnr3GlThread()
{
    g_fnr3GlThread = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
}

void Fnr3GlThread::Loop()
{
    m_makeCurrent(true);
    m_core = std::make_unique<Fnr3GlBackend>(m_getProc, m_gles);
    {
        if (const char *lazy = std::getenv("PS2X_GL_LAZY"))
            m_core->lazyClut = lazy[0] != '0';
        const char *map = std::getenv("PS2X_GL_MAP");
        m_core->mapVertices = map ? map[0] != '0' : m_gles;
        m_core->keepVerticesMapped = map ? map[0] == '2' : m_gles;
    }
#if defined(__ANDROID__)
    fnr3android::startWorker("GL");
#endif
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_ready = m_core->Ready();
        m_started = true;
    }
    m_progress.notify_all();
    double busy = 0.0, last = nowMs();
    uint64_t memoBefore = 0;
    uint64_t newBefore = 0, plainBefore = 0;
    Fnr3GlBackend::Stats before;
    uint64_t pictures = 0;
    for (;;)
    {
        std::unique_ptr<Chunk> chunk;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait(lock, [this]() { return m_stop || !m_queue.empty(); });
            if (m_queue.empty())
                break;
            chunk = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_progress.notify_all();
        // FNR3-PROF: one chunk of 8 is timed and counts for all (the clock is slow on phones, and there are hundreds per picture).
        const bool timedChunk = (++g_timeSample & 7u) == 0u;
        const double t0 = timedChunk ? nowMs() : 0.0;
        try
        {
            Execute(*chunk);
        }
        catch (const std::exception &error)
        {
            std::fprintf(stderr, "[fnr3:gl] command failed: %s\n", error.what());
        }
        const uint32_t captured = static_cast<uint32_t>(chunk->displays.size());
        pictures += captured;
        const double t1 = timedChunk || captured ? nowMs() : 0.0;
        if (timedChunk)
            busy += (t1 - t0) * 8.0;
        chunk->clear();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_capturesQueued -= captured;
            m_free.push_back(std::move(chunk));
        }
        m_progress.notify_all();
        if (t1 - last >= 5000.0)
        {
            const Fnr3GlBackend::Stats &s = m_core->stats;
            const double n = std::max<double>(1.0, static_cast<double>(pictures));
            std::fprintf(stderr,
                         "[perf:gpu] window=%.1fs thread_busy=%.2fs pictures=%llu | per picture: draws=%.0f new_textures=%.1f (%.2f ms) checked=%.0f "
                         "(%.2f ms) cpu_sprites=%.0f (%.2f ms) drawing=%.2f ms vertices=%.2f ms read=%.2f ms take=%.2f ms uploads=%.2f ms (%.0f KB) clut=%.0f (%.2f ms) slow_sprites=%.1f fbo=%.0f kverts=%.1f readbacks=%.1f loads=%.1f cpu_pictures=%.2f unsupported=%.1f kept_sprites=%.1f new_sprites=%.1f plain_sprites=%.1f\n",
                         (t1 - last) / 1000.0, busy / 1000.0, static_cast<unsigned long long>(pictures), (s.gpuDraws - before.gpuDraws) / n,
                         (s.texDecodes - before.texDecodes) / n, (s.decodeMs - before.decodeMs) / n, (s.texRehash - before.texRehash) / n,
                         (s.hashMs - before.hashMs) / n, (s.cpuPrims - before.cpuPrims) / n, (s.cpuMs - before.cpuMs) / n, (s.drawMs - before.drawMs) / n,
                         (s.uploadMs - before.uploadMs) / n, (s.readMs - before.readMs) / n, (s.takeMs - before.takeMs) / n, (s.imageMs - before.imageMs) / n,
                         (s.imageBytes - before.imageBytes) / n / 1024.0, (s.clutLoads - before.clutLoads) / n, (s.clutMs - before.clutMs) / n,
                         (s.slowSprites - before.slowSprites) / n, (s.fboSwitches - before.fboSwitches) / n, (s.vertices - before.vertices) / n / 1000.0,
                         (s.readbacks - before.readbacks) / n, (s.targetLoads - before.targetLoads) / n, (s.cpuPictures - before.cpuPictures) / n,
                         (s.unsupported - before.unsupported) / n, static_cast<double>(g_spriteMemoHits - memoBefore) / n,
                         static_cast<double>(g_spriteMemoNew - newBefore) / n, static_cast<double>(g_spritePlain - plainBefore) / n);
            memoBefore = g_spriteMemoHits;
            newBefore = g_spriteMemoNew;
            plainBefore = g_spritePlain;
            before = s;
            busy = 0.0;
            pictures = 0;
            last = t1;
        }
    }
    m_core.reset();
    m_makeCurrent(false);
}

void Fnr3GlThread::Execute(Chunk &chunk)
{
    const bool timedUpload = (++g_timeSample & 15u) == 0u;
    const double uploadStart = timedUpload ? nowMs() : 0.0;
    const uint32_t firstVertex = m_core->UploadVertices(chunk.vertices.data(), chunk.vertices.size());
    if (timedUpload)
        m_core->stats.uploadMs += (nowMs() - uploadStart) * 16.0;
    for (const Command &c : chunk.commands)
    {
        switch (c.kind)
        {
        case Kind::Draw:
        {
            // FNR3-PROF: reading the clock is slow on phones (a sixth of this thread with over 2000 draws and palettes
            // per picture), so one of 16 is measured and counts for all of them.
            const bool timed = (++g_timeSample & 15u) == 0u;
            const double t0 = timed ? nowMs() : 0.0;
            m_core->repaints = Fnr3GlBackend::Repaints(chunk.states[c.index], chunk.vertices.data() + c.first, c.count);
            m_core->DrawVertices(chunk.states[c.index], firstVertex + c.first, c.count);
            if (timed)
                m_core->stats.drawMs += (nowMs() - t0) * 16.0;
            break;
        }
        case Kind::CpuPrimitive:
            m_core->Submit(chunk.primitives[c.index]);
            break;
        case Kind::LoadClut:
        {
            const bool timed = (++g_timeSample & 15u) == 0u;
            const double t0 = timed ? nowMs() : 0.0;
            m_core->LoadClut(chunk.setups[c.index].tex0, chunk.setups[c.index].texclut);
            if (timed)
                m_core->stats.clutMs += (nowMs() - t0) * 16.0;
            ++m_core->stats.clutLoads;
        }
            break;
        case Kind::BeginTransfer:
            m_core->BeginTransfer(chunk.setups[c.index].transfer);
            break;
        case Kind::Upload:
        {
            const bool timed = (++g_timeSample & 15u) == 0u;
            const double t0 = timed ? nowMs() : 0.0;
            m_core->UploadImage(chunk.bytes.data() + c.first, c.count);
            if (timed)
                m_core->stats.imageMs += (nowMs() - t0) * 16.0;
            m_core->stats.imageBytes += c.count;
        }
            break;
        case Kind::TextureFlush:
            m_core->TextureFlush();
            break;
        case Kind::Clear:
            m_core->ClearFramebuffer(chunk.contexts[c.index], c.args[0]);
            break;
        case Kind::WriteVram:
            m_core->WriteVram(c.args[0], c.args[1], c.args[2], c.args[3], c.args[4], c.args[5]);
            break;
        case Kind::Capture:
        {
            PresentationFrame frame;
            m_core->CaptureDisplay(chunk.displays[c.index], frame);
            if (frame)
            {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                std::swap(m_frame, frame);
            }
            break;
        }
        case Kind::Call:
            chunk.calls[c.index]();
            break;
        }
    }
}

void Fnr3GlThread::Publish()
{
    if (m_open->commands.empty())
        return;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_capturesQueued += static_cast<uint32_t>(m_open->displays.size());
    m_queue.push_back(std::move(m_open));
    m_wake.notify_one();
    if (m_queue.size() > kMaxQueuedChunks || m_capturesQueued > kMaxQueuedPictures)
    {
        const double t0 = nowMs();
        m_progress.wait(lock, [this]() { return m_queue.size() <= kMaxQueuedChunks && m_capturesQueued <= kMaxQueuedPictures; });
        g_fnr3ProfHost[6].fetch_add(static_cast<uint64_t>((nowMs() - t0) * 1.0e6), std::memory_order_relaxed);
        g_fnr3ProfHost[7].fetch_add(1u, std::memory_order_relaxed);
    }
    if (!m_free.empty())
    {
        m_open = std::move(m_free.back());
        m_free.pop_back();
    }
    else
        m_open = std::make_unique<Chunk>();
}

Fnr3GlThread::Command &Fnr3GlThread::Add(Kind kind)
{
    if (m_open->commands.size() >= kChunkCommands || m_open->vertices.size() >= kChunkVertices || m_open->bytes.size() > (1u << 20))
        Publish();
    m_open->commands.emplace_back();
    m_open->commands.back().kind = kind;
    return m_open->commands.back();
}

// Nothing was sent since the vblank, so this place in the stream is the vblank itself: note what the display shows.
void Fnr3GlThread::CheckVblank()
{
    if (!m_regs)
        return;
    const uint64_t tick = fnr3gfx::tickFor(*m_regs); // FNR3-GFX
    if (tick == m_lastTick)
        return;
    m_lastTick = tick;
    const fnr3gfx::StreamRegs now = fnr3gfx::regsFor(*m_regs);
    GSPresentationRequest d{};
    d.pmode = now.pmode;
    d.smode2 = now.smode2;
    d.dispfb1 = now.dispfb1;
    d.display1 = now.display1;
    d.dispfb2 = now.dispfb2;
    d.display2 = now.display2;
    d.bgcolor = now.bgcolor;
    d.vsyncTick = tick;
    Command &c = Add(Kind::Capture);
    c.index = static_cast<uint32_t>(m_open->displays.size());
    m_open->displays.push_back(d);
    Publish();
}

void Fnr3GlThread::Call(std::function<void()> work) const
{
    auto *self = const_cast<Fnr3GlThread *>(this);
    bool done = false;
    Command &c = self->Add(Kind::Call);
    c.index = static_cast<uint32_t>(self->m_open->calls.size());
    self->m_open->calls.push_back([&]()
                                  {
                                      work();
                                      std::lock_guard<std::mutex> lock(m_mutex);
                                      done = true; });
    self->Publish();
    std::unique_lock<std::mutex> lock(self->m_mutex);
    self->m_progress.wait(lock, [&]() { return done; });
}

// FNR3-SAME: one more triangle for the draw that was submitted last, with the same settings. False when that is not
// possible (the usual way then does everything).
bool fnr3ExtendDraw(const GSVertex *v) { return g_fnr3GlThread && g_fnr3GlThread->Extend(v); }

bool Fnr3GlThread::Extend(const GSVertex *v)
{
    Chunk &chunk = *m_open;
    if (chunk.commands.empty() || chunk.vertices.size() >= kChunkVertices || !fnr3gfx::g_enabled.load(std::memory_order_relaxed) ||
        fnr3gfx::g_stream.vsyncTick != m_lastTick)
        return false;
    Command &last = chunk.commands.back();
    if (last.kind != Kind::Draw)
        return false;
    const GSDrawState &s = chunk.states[last.index];
    if (s.prim.type != GS_PRIM_TRIANGLE)
        return false;
    const uint32_t zpsm = s.context.zbuf.psm;
    const double zScale = sixteen(zpsm) ? 1.0 / 65535.0 : zpsm == GS_PSM_Z24 ? 1.0 / 16777215.0 : 1.0 / 4294967295.0;
    const float ofx = static_cast<float>(s.context.xyoffset.ofx >> 4), ofy = static_cast<float>(s.context.xyoffset.ofy >> 4);
    const float kShift = (0.5f - 1.0f / 32.0f) / g_res; // see BuildVertices
    Fnr3GlBackend::Vertex out[3];
    for (int i = 0; i < 3; ++i)
    {
        const GSVertex &color = s.prim.iip ? v[i] : v[2];
        Fnr3GlBackend::Vertex &o = out[i];
        o.x = v[i].x - ofx + kShift;
        o.y = v[i].y - ofy + kShift;
        o.z = static_cast<float>(std::min(1.0, v[i].z * zScale));
        o.s = s.prim.fst ? v[i].u / 16.0f : v[i].s;
        o.t = s.prim.fst ? v[i].v / 16.0f : v[i].t;
        o.q = s.prim.fst ? 1.0f : v[i].q;
        o.r = color.r;
        o.g = color.g;
        o.b = color.b;
        o.a = color.a;
        o.fog = static_cast<float>(v[i].fog);
    }
    chunk.vertices.insert(chunk.vertices.end(), out, out + 3);
    last.count += 3u;
    return true;
}

void Fnr3GlThread::Submit(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
        return;
    CheckVblank();
    if (!Fnr3GlBackend::DrawsOnGpu(batch.state))
    {
        Command &c = Add(Kind::CpuPrimitive);
        c.index = static_cast<uint32_t>(m_open->primitives.size());
        m_open->primitives.push_back(batch);
        return;
    }
    const_cast<GSPrimitiveBatch &>(batch).state.prim.type = Fnr3GlBackend::PrimKind(batch.state.prim.type);
    Chunk *chunk = m_open.get();
    Command *last = chunk->commands.empty() ? nullptr : &chunk->commands.back();
    if (!last || last->kind != Kind::Draw || chunk->vertices.size() >= kChunkVertices ||
        std::memcmp(&chunk->states[last->index], &batch.state, sizeof(GSDrawState)) != 0)
    {
        last = &Add(Kind::Draw);
        chunk = m_open.get();
        last->index = static_cast<uint32_t>(chunk->states.size());
        last->first = static_cast<uint32_t>(chunk->vertices.size());
        chunk->states.emplace_back();
        std::memcpy(static_cast<void *>(&chunk->states.back()), &batch.state, sizeof(GSDrawState));
    }
    Fnr3GlBackend::BuildVertices(batch.state, batch, false, chunk->vertices);
    last->count = static_cast<uint32_t>(chunk->vertices.size()) - last->first;
}

void Fnr3GlThread::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if ((!indexed8(tex0.psm) && !indexed4(tex0.psm)) || tex0.cld == 0u || tex0.cld > 5u)
        return;
    CheckVblank();
    Command &c = Add(Kind::LoadClut);
    c.index = static_cast<uint32_t>(m_open->setups.size());
    m_open->setups.emplace_back();
    m_open->setups.back().tex0 = tex0;
    m_open->setups.back().texclut = texclut;
}

void Fnr3GlThread::BeginTransfer(const GSTransferCommand &command)
{
    CheckVblank();
    Command &c = Add(Kind::BeginTransfer);
    c.index = static_cast<uint32_t>(m_open->setups.size());
    m_open->setups.emplace_back();
    m_open->setups.back().transfer = command;
}

void Fnr3GlThread::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    CheckVblank();
    Command &c = Add(Kind::Upload);
    c.first = static_cast<uint32_t>(m_open->bytes.size());
    c.count = sizeBytes;
    m_open->bytes.insert(m_open->bytes.end(), data, data + sizeBytes);
}

void Fnr3GlThread::TextureFlush()
{
    CheckVblank();
    Add(Kind::TextureFlush);
}

// Called by the host window's thread too, so it must not touch the open chunk; Sync and the readers publish.
void Fnr3GlThread::Flush() {}

void Fnr3GlThread::Sync(GSSyncReason reason)
{
    if (reason == GSSyncReason::Presentation)
        return;
    Call([this, reason]() { m_core->Sync(reason); });
}

PresentationFrame Fnr3GlThread::Present(const GSPresentationRequest &)
{
    std::lock_guard<std::mutex> lock(m_frameMutex);
    return m_frame;
}

bool Fnr3GlThread::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    CheckVblank();
    Command &c = Add(Kind::Clear);
    c.index = static_cast<uint32_t>(m_open->contexts.size());
    c.args[0] = rgba;
    m_open->contexts.push_back(context);
    return context.frame.fbw != 0u && (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24 ||
                                       context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S);
}

void Fnr3GlThread::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    CheckVblank();
    Command &c = Add(Kind::WriteVram);
    const uint32_t args[6] = {psm, base, bw, x, y, value};
    std::memcpy(c.args, args, sizeof(args));
}

void Fnr3GlThread::Initialize(uint8_t *vram, uint32_t vramSize)
{
    Call([=, this]() { m_core->Initialize(vram, vramSize); });
}

void Fnr3GlThread::Reset()
{
    Call([this]() { m_core->Reset(); });
}

uint32_t Fnr3GlThread::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    uint32_t result = 0;
    Call([&]() { result = m_core->ConsumeLocalToHostBytes(dst, maxBytes); });
    return result;
}

uint32_t Fnr3GlThread::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    uint32_t result = 0;
    Call([&]() { result = m_core->ReadVram(psm, base, bw, x, y); });
    return result;
}

void Fnr3GlThread::SnapshotVram(std::vector<uint8_t> &out) const
{
    Call([&]() { m_core->SnapshotVram(out); });
}

GSTransferSnapshot Fnr3GlThread::GetTransferSnapshot() const
{
    GSTransferSnapshot result;
    Call([&]() { result = m_core->GetTransferSnapshot(); });
    return result;
}
