#pragma once
// FNR3-GL: draws the game's big pictures (the back buffer and the display buffer) on the graphics chip.
// GS local memory stays on the CPU side with everything small or awkward: uploads, palettes, transfers and the
// little render-to-texture sprites, all done by GSCpuBackend. Every 8 KB page of local memory has one owner: local
// memory itself, or the GPU target that drew it last; whoever needs a page held by the other side copies it first.
#include "runtime/gs/fnr3_gl_api.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_cpu_backend.h"

#include <array>
#include <bitset>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class Fnr3GlBackend final : public GSRasterBackend
{
public:
    // The caller's thread must have a current GL context for every call (see the threaded wrapper).
    Fnr3GlBackend(fnr3gl::Api::GetProc getProc, bool gles);
    ~Fnr3GlBackend() override;
    bool Ready() const { return m_ready; }

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;
    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;
    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // Copies the GPU picture of the buffer at fbp (pages) as RGBA8 rows; false when the GPU has none.
    bool ReadTarget(uint32_t fbp, uint32_t width, uint32_t height, std::vector<uint32_t> &rgba);

    struct Stats
    {
        uint64_t prims = 0, gpuDraws = 0, cpuPrims = 0, texDecodes = 0, texDecodeTexels = 0, texHits = 0, texRehash = 0;
        uint64_t fboSwitches = 0, clutLoads = 0, imageBytes = 0, vertices = 0;
        uint64_t readbacks = 0, targetLoads = 0, unsupported = 0, cpuPictures = 0, slowSprites = 0;
        double decodeMs = 0, cpuMs = 0, drawMs = 0, hashMs = 0, uploadMs = 0, readMs = 0, takeMs = 0, imageMs = 0, clutMs = 0;
    };
    Stats stats;
    // Place pixels as the CPU renderer does (it tests pixel middles, half a pixel off the GS), for comparisons.
    bool compareMode = false;

    struct Vertex
    {
        float x, y, z;
        float s, t, q;
        uint8_t r, g, b, a;
        float fog;
    };
    static bool DrawsOnGpu(const GSDrawState &state);
    // The vertices of a primitive (two triangles for a sprite or point). Needs no GL: the game's thread builds them.
    static void BuildVertices(const GSDrawState &state, const GSPrimitiveBatch &batch, bool compareMode, std::vector<Vertex> &out);
    // Triangle strips and fans arrive as single triangles; one name for all of them lets them share a draw.
    static GSPrimType PrimKind(GSPrimType type);
    uint32_t UploadVertices(const Vertex *vertices, size_t count); // returns the first one's place for DrawVertices
    void DrawVertices(const GSDrawState &state, uint32_t first, size_t count);
    // FNR3-SMALL: true when these vertices paint every page of the scissor area anew (a clear): what lay there is not needed.
    static bool Repaints(const GSDrawState &state, const Vertex *vertices, size_t count);
    bool repaints = false; // about the next DrawVertices
    // FNR3-LAZY: most palette loads repeat ones whose contents are known by hash, so the usual kind waits until a texture
    // needs the colours themselves or its memory is about to change.
    bool lazyClut = true;
    void ResolveClut();
    // The picture the display shows at a vblank. GPU pictures come back one call later, so nothing waits for the GPU.
    void CaptureDisplay(const GSPresentationRequest &display, PresentationFrame &out);

    // FNR3-SHARE: the window's GL context shares textures with this one, so it can show the picture as it is; nothing
    // is read back. The pictures go round between a few textures.
    struct SharedPicture
    {
        fnr3gl::GLuint tex = 0; // 0: none, the picture (if any) comes as pixels
        uint32_t w = 0, h = 0;  // the shown part of the 640x512 texture
        fnr3gl::GLsync ready = nullptr;
        uint64_t serial = 0; // FNR3-PACE: counts the pictures
        uint64_t tick = 0;   // FNR3-EVEN: the game's vblank it belongs to
    };
    bool sharePictures = false;
    bool keepVerticesMapped = false; // FNR3-STORAGE: the vertex buffers stay writable all the time (no driver calls)
    bool mapVertices = false; // write vertices into the buffer itself (phone drivers copy or wait for BufferSubData)
    // Window thread, once per refresh of the screen: the picture to show now; it stays untouched until the next call.
    // FNR3-EVEN: now and refresh in milliseconds; pictures wait in a short line and each stays as long as the game meant it to.
    SharedPicture AcquireShared(double now, double refresh);

private:
    using Pages = std::bitset<512>;
    struct Depth
    {
        uint32_t zbp = 0, fbw = 0, psm = 0;
        fnr3gl::GLuint tex = 0;
        fnr3gl::GLuint samples = 0; // FNR3-MSAA: the same depth with several samples
    };
    struct Target
    {
        uint32_t fbp = 0, fbw = 0, psm = 0;
        fnr3gl::GLuint tex = 0;
        uint64_t lastDraw = 0;
        Pages owned; // pages whose newest contents are only in tex
        Pages valid; // pages where tex holds the newest contents
        std::unordered_map<fnr3gl::GLuint, fnr3gl::GLuint> fbos; // by depth texture
        // FNR3-MSAA: the picture with several samples in every dot, where the game draws its 3D scene
        fnr3gl::GLuint samples = 0;
        bool samplesOld = true, samplesNew = false; // tex has newer contents than the samples; the samples have newer ones than tex
        std::unordered_map<fnr3gl::GLuint, fnr3gl::GLuint> sampleFbos; // by depth buffer
    };
    struct Program
    {
        fnr3gl::GLuint id = 0;
        fnr3gl::GLint scale = -1, texSize = -1, aref = -1, clampMin = -1, clampMax = -1, region = -1, wrap = -1, fogColor = -1,
                      srcScale = -1;
        float kept[4][4]{};
    };
    struct TextureUse
    {
        uint64_t versionSum = 0; // newest page version it was built from
        fnr3gl::GLuint tex = 0;
        uint64_t content = 0;
    };
    struct TextureEntry
    {
        fnr3gl::GLuint tex = 0;
        uint64_t lastUse = 0;
        uint32_t texels = 0;
        uint32_t w = 0, h = 0;
    };
    struct Bound
    {
        fnr3gl::GLuint tex = 0;
        bool fromTarget = false;
        uint32_t w = 1, h = 1; // size of the GL texture
    };

    // GL state already set is not set again: drivers make every call cost, phones most of all.
    enum Slot
    {
        kSlotViewport, kSlotScissor, kSlotDepthFunc, kSlotBlendColor, kSlotBlendFunc, kSlotBlendEq, kSlotBlend, kSlotProgram,
        kSlotColorMask, kSlotDepthMask, kSlotDepthTest, kSlotFbo, kSlotTexture, kSlotCount
    };
    bool Changed(int slot, uint64_t value);
    void BindTex(fnr3gl::GLuint id);
    void CopyPicture(Target &target);
    void FlushDraws();
    void EndFrame();
    Target *FindPicture(uint32_t fbp, uint32_t fbw);
    void TakePicture(int index, PresentationFrame &out);
    void SharePicture(Target &t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t tick);
    Program &GetProgram(uint32_t key);
    Target &GetTarget(const GSFrameReg &frame);
    Depth &GetDepth(const GSZbufReg &zbuf, uint32_t fbw);
    void BindTarget(Target &target, Depth *depth);
    void BindForDrawing(Target &t, Depth *depth); // FNR3-MSAA
    void Settle(Target &t);                       // FNR3-MSAA: brings tex up to date
    Bound BindTexture(const GSDrawState &s, const Target &drawTarget);
    fnr3gl::GLuint DecodeTexture(const GSDrawState &s, uint32_t &w, uint32_t &h);
    void SetSampler(const GSDrawState &s, bool manual);
    void CpuWillRead(const Pages &pages);
    void TakeBack(const Pages &pages);
    void Fill(const Pages &pages); // FNR3-WAITING
    void CpuWrote(const Pages &pages, const Pages &whole = {}, bool fill = true);
    static Pages WholePages(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
    void ReadBack(Target &target);
    void LoadFromVram(Target &target, const Pages &pages);
    uint64_t PageHash(uint32_t page); // FNR3-PAGEHASH
    void NoteSlowSprite(const GSPrimitiveBatch &batch);
    bool FastSprite(const GSPrimitiveBatch &batch);
    static const Pages &Span(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
    Pages TransferPages(const GSTransferCommand &c, bool source) const;

    fnr3gl::Api gl;
    bool m_ready = false;
    bool m_gles = false;
    fnr3gl::Api::GetProc m_getProc = nullptr;
    GSCpuBackend m_cpu;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;

    std::vector<Vertex> m_vertices;
    GSDrawState m_state{};
    bool m_hasState = false;
    Pages m_uploadPages;

    std::vector<std::unique_ptr<Target>> m_targets;
    std::vector<std::unique_ptr<Depth>> m_depths;
    std::unordered_map<uint32_t, Program> m_programs;
    std::array<uint64_t, 512> m_pageVersion{};
    uint64_t m_nextVersion = 1;
    std::unordered_map<uint64_t, TextureUse> m_textureUses;    // by registers and palette
    std::unordered_map<uint64_t, TextureEntry> m_textureCache; // by content
    uint64_t m_frame = 0;
    uint64_t m_cachedTexels = 0;
    fnr3gl::GLuint m_copyTex = 0;
    fnr3gl::GLuint m_copyFbo = 0;
    fnr3gl::GLuint m_vao = 0;
    static constexpr int kBuffers = 6;
    fnr3gl::GLuint m_vbo[kBuffers]{};
    struct
    {
        bool waits = false;   // the load below has not been done yet
        bool plain = false;   // the palette is one whole 256 colour load of 32 bits, from cbp as of version
        bool known = false;   // hash is right
        uint64_t hash = 0, version = 0;
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
    } m_palette;
    struct PaletteHash
    {
        uint64_t version = ~0ull, hash = 0;
    };
    std::vector<PaletteHash> m_paletteHashes;
    uint8_t *m_vboPlace[kBuffers]{};      // FNR3-STORAGE
    void KeepVerticesMapped();
    fnr3gl::GLsync m_vboDone[kBuffers]{}; // signalled when the GPU no longer reads that buffer
    int m_vboIndex = 0;
    struct PendingPicture
    {
        fnr3gl::GLuint pbo = 0;
        bool pending = false;
        uint32_t width = 0, height = 0, fbp = 0;
    };
    PendingPicture m_pictures[2];
    int m_nextPicture = 0;
    static constexpr int kShared = 6; // shown, shown before, up to 3 waiting, being drawn
    SharedPicture m_shared[kShared];
    fnr3gl::GLuint m_sharedFbo[kShared]{};
    int m_sharedHeld = -1, m_sharedBefore = -1, m_sharedNext = 0;
    std::deque<int> m_sharedWaiting; // FNR3-EVEN: not shown yet, the oldest first
    double m_sharedShownAt = 0.0;
    bool m_sharedValid = false;
    std::mutex m_sharedMutex;
    const Target *m_shownTarget = nullptr;
    uint64_t m_shownDraw = 0;
    size_t m_vboOffset = 0;
    bool m_vboFresh = true;
    std::array<uint64_t, kSlotCount> m_slots = []() { std::array<uint64_t, kSlotCount> a; a.fill(~0ull); return a; }();
    std::unordered_map<fnr3gl::GLuint, uint32_t> m_samplers;
    int m_copyWidth = 0;
    std::vector<uint32_t> m_scratch;
    std::vector<uint32_t> m_spriteColumns, m_spriteWords, m_spriteRows; // FastSprite
    std::vector<uint8_t> m_spriteBytes;
    std::vector<uint8_t> m_indices;
    std::unordered_map<std::string, uint32_t> m_warned;
    void Warn(const char *what, const GSDrawState &s);
};

struct GSRegisters;

// Fnr3GlBackend on its own thread. The game's thread only packs vertices and commands into chunks.
class Fnr3GlThread final : public GSRasterBackend
{
public:
    // makeCurrent(true) binds the GL context to the calling thread, makeCurrent(false) releases it.
    Fnr3GlThread(std::function<void(bool)> makeCurrent, fnr3gl::Api::GetProc getProc, bool gles, const GSRegisters *regs);
    ~Fnr3GlThread() override;
    bool Ready() const { return m_ready; }
    void SetSharing(bool share) { m_core->sharePictures = share; } // before the first picture
    Fnr3GlBackend::SharedPicture AcquireShared(double now, double refresh) { return m_core->AcquireShared(now, refresh); }

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;
    void Submit(const GSPrimitiveBatch &batch) override;
    bool Extend(const GSVertex *triangle); // FNR3-SAME
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;
    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

private:
    enum class Kind : uint8_t
    {
        Draw,
        CpuPrimitive,
        LoadClut,
        BeginTransfer,
        Upload,
        TextureFlush,
        Clear,
        WriteVram,
        Capture,
        Call,
    };
    struct Command
    {
        Kind kind = Kind::Draw;
        uint32_t index = 0; // into the chunk's array for this kind
        uint32_t first = 0, count = 0;
        uint32_t args[6]{};
    };
    struct Setup
    {
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
    };
    struct Chunk
    {
        std::vector<Command> commands;
        std::vector<Fnr3GlBackend::Vertex> vertices;
        std::vector<GSDrawState> states;
        std::vector<GSPrimitiveBatch> primitives;
        std::vector<Setup> setups;
        std::vector<GSContext> contexts;
        std::vector<GSPresentationRequest> displays;
        std::vector<std::function<void()>> calls;
        std::vector<uint8_t> bytes;
        void clear();
    };

    Command &Add(Kind kind);
    void CheckVblank();
    void Publish();
    void Call(std::function<void()> work) const; // runs on the GL thread after everything before it, and waits
    void Loop();
    void Execute(Chunk &chunk);

    std::function<void(bool)> m_makeCurrent;
    fnr3gl::Api::GetProc m_getProc;
    bool m_gles;
    const GSRegisters *m_regs;
    std::unique_ptr<Fnr3GlBackend> m_core;
    bool m_ready = false;

    std::unique_ptr<Chunk> m_open;
    uint64_t m_lastTick = 0;

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_progress;
    std::deque<std::unique_ptr<Chunk>> m_queue;
    std::vector<std::unique_ptr<Chunk>> m_free;
    uint32_t m_capturesQueued = 0;
    bool m_stop = false;
    bool m_started = false;

    mutable std::mutex m_frameMutex;
    PresentationFrame m_frame;
    std::thread m_thread;
};
