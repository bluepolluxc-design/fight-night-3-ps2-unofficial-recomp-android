#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include <cstring>
#include "fnr3_android.h" // FNR3-ANDROID
#include "fnr3_touch.h" // FNR3-TOUCH
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#if defined(__ANDROID__)
#include <jni.h>
#include "fnr3_icons.h"
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#endif

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

#if defined(__ANDROID__)
extern std::atomic<bool> g_fnr3Scene; // FNR3-TOUCH: ps2_runtime.cpp
extern std::atomic<bool> g_fnr3Menu;  // FNR3-MENU: ps2_runtime.cpp
int fnr3ShownFps();                   // FNR3-PACE: ps2_runtime.cpp
bool fnr3FilmOn(uint64_t tick);

// FNR3-ANDROID: touch controls, thin white outlines and white icons laid over the picture.
namespace fnr3android
{
    namespace
    {
        std::atomic<uint16_t> g_buttons{0u};
        std::atomic<uint32_t> g_sticks{0x80808080u};
        std::atomic<int64_t> g_alive{0};
        std::atomic<bool> g_connected{false};  // a controller is connected (GameActivity.java says so)
        std::atomic<bool> g_controller{false}; // ... and in use: the buttons on the screen are gone

        int64_t nowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        using fnr3touch::Stick;
        fnr3touch::Touch g_touch;    // main loop
        std::mutex g_punchMutex;     // the punches are read by the game's thread

        // FNR3-TAP: a quick tap or flick can start and end between two looks of the game, which then never sees it.
        // Every press and every pushed stick therefore lasts at least this long.
        constexpr int64_t kShortestMs = 75;
        int64_t g_pressedAt[16] = {};
        uint16_t g_lastPressed = 0u;

        uint16_t lengthen(uint16_t pressed, int64_t now)
        {
            uint16_t out = pressed;
            for (int i = 0; i < 16; ++i)
            {
                const uint16_t bit = static_cast<uint16_t>(1u << i);
                if ((pressed & bit) && !(g_lastPressed & bit))
                    g_pressedAt[i] = now;
                if (!(pressed & bit) && g_pressedAt[i] != 0 && now - g_pressedAt[i] < kShortestMs)
                    out |= bit;
            }
            g_lastPressed = pressed;
            return out;
        }

        // The furthest point of the last flick, held for a moment when the finger is already gone.
        struct Flick
        {
            float x = 0.0f, y = 0.0f;
            int64_t at = 0;
        };
        Flick g_flick[2];

        void lengthen(Stick &stick, Flick &flick, int64_t now)
        {
            const float length = std::hypot(stick.x, stick.y);
            if (stick.finger >= 0)
            {
                if (length > 0.6f)
                    flick = {stick.x, stick.y, now};
                return;
            }
            if (flick.at != 0 && now - flick.at < kShortestMs)
            {
                stick.x = flick.x;
                stick.y = flick.y;
            }
            else
                flick.at = 0;
        }

        uint8_t axis(float v) { return static_cast<uint8_t>(std::lround(std::fmin(255.0f, std::fmax(0.0f, 128.0f + v * 127.0f)))); }

        void shape(uint16_t mask, Vector2 c, float r, Color ink)
        {
            const float t = r * 0.18f;
            const auto line = [&](float x0, float y0, float x1, float y1)
            { DrawLineEx({c.x + x0 * r, c.y + y0 * r}, {c.x + x1 * r, c.y + y1 * r}, t, ink); };
            if (mask == PAD_CROSS)
            {
                line(-0.7f, -0.7f, 0.7f, 0.7f);
                line(-0.7f, 0.7f, 0.7f, -0.7f);
            }
            else if (mask == PAD_CIRCLE)
                DrawRing(c, r * 0.68f, r * 0.68f + t, 0.0f, 360.0f, 32, ink);
            else if (mask == PAD_SQUARE)
                DrawRectangleLinesEx({c.x - r * 0.7f, c.y - r * 0.7f, r * 1.4f, r * 1.4f}, t, ink);
            else
            {
                line(0.0f, -0.8f, 0.8f, 0.6f);
                line(0.8f, 0.6f, -0.8f, 0.6f);
                line(-0.8f, 0.6f, 0.0f, -0.8f);
            }
        }

        // FNR3-PACE: how many new pictures were really shown in the last second, twice a second, so a drop can be seen while playing.
        // White: fine. Yellow and red: fewer than chosen. Ring scenes and films have a slower rhythm of their own: always white.
        void fpsText(uint64_t tick, float w, float h)
        {
            static const int s_wanted = []() { const char *e = std::getenv("PS2X_GAME_FPS"); return e && std::atoi(e) == 30 ? 30 : 60; }();
            const int fps = fnr3ShownFps();
            char text[24];
            std::snprintf(text, sizeof(text), "%d FPS", fps);
            const bool judge = !g_fnr3Scene.load(std::memory_order_relaxed) && !fnr3FilmOn(tick);
            const Color ink = judge && fps * 10 < s_wanted * 7 ? Color{255, 90, 80, 230} : judge && fps * 100 < s_wanted * 92 ? Color{255, 205, 70, 230} : Color{255, 255, 255, 165};
            const int size = static_cast<int>(h * 0.034f);
            DrawText(text, static_cast<int>(w * 0.5f) - MeasureText("30 FPS", size) / 2, static_cast<int>(h * 0.957f), size, ink);
        }
    }

    void setController(bool connected)
    {
        g_connected.store(connected);
        std::fprintf(stderr, "[fnr3:android] controller %s\n", connected ? "connected" : "gone");
    }
    void testArrange(bool on)
    {
        if (on)
            g_touch.editing = true;
        else
            g_touch.stopEditing();
    }
    bool controller() { return g_controller.load(std::memory_order_relaxed); }

    // The buttons on the screen go away when a controller connects and come back when it is gone. A finger on the
    // screen also brings them back until the controller is used again, so nobody is ever left without any buttons.
    static bool controllerInUse(int64_t now)
    {
        static bool s_was = false, s_touched = false;
        static int64_t s_touchedAt = 0;
        const bool connected = g_connected.load();
        if (connected != s_was)
        {
            s_was = connected;
            s_touched = false;
        }
        if (connected && GetTouchPointCount() > 0)
        {
            s_touched = true;
            s_touchedAt = now;
        }
        if (s_touched && now - s_touchedAt > 300)
        {
            bool used = false;
            for (int b = 1; b <= GAMEPAD_BUTTON_RIGHT_THUMB; ++b)
                used |= IsGamepadButtonDown(0, b);
            for (int a = GAMEPAD_AXIS_LEFT_X; a <= GAMEPAD_AXIS_RIGHT_Y; ++a)
                used |= std::fabs(GetGamepadAxisMovement(0, a)) > 0.5f;
            if (used)
                s_touched = false;
        }
        return connected && !s_touched;
    }

    void touchFrame(uint64_t vsyncTick)
    {
        const float w = static_cast<float>(GetScreenWidth()), h = static_cast<float>(GetScreenHeight());
        static const bool s_fps = []() { const char *e = std::getenv("PS2X_SHOW_FPS"); return !e || e[0] != '0'; }(); // the app's own switch
        if (s_fps)
            fpsText(vsyncTick, w, h);
        const int64_t now = nowMs();
        const bool withController = controllerInUse(now);
        g_controller.store(withController);
        if (withController)
            g_touch.stopEditing();
        g_alive.store(g_touch.editing ? now - 5000 : now, std::memory_order_relaxed); // the game waits while the buttons are arranged
        if (withController)
        {
            g_buttons.store(0u);
            g_sticks.store(0x80808080u);
            {
                std::lock_guard<std::mutex> lock(g_punchMutex);
                g_touch.frame(nullptr, 0, w, h, now);
            }
            return; // a real controller needs no buttons on the screen
        }
        static const char *const s_file = std::getenv("PS2X_TOUCH_FILE"); // the player's own places, sizes and opacity
        static bool s_ready = false;
        if (!s_ready)
        {
            s_ready = true;
            const char *layout = std::getenv("PS2X_TOUCH_LAYOUT");
            const int l = layout ? std::atoi(layout) : 0;
            g_touch.layout = l == 1 ? fnr3touch::PunchStick : l == 2 ? fnr3touch::AllButtons : fnr3touch::Punches;
            if (FILE *f = s_file ? std::fopen(s_file, "rb") : nullptr)
            {
                char text[4096];
                text[std::fread(text, 1, sizeof(text) - 1, f)] = 0;
                std::fclose(f);
                g_touch.load(text);
            }
        }
        fnr3touch::Finger fingers[16];
        int count = 0;
        for (int i = 0; i < GetTouchPointCount() && i < 16; ++i)
        {
            const Vector2 p = GetTouchPosition(i);
            fingers[count++] = {GetTouchPointId(i), p.x, p.y};
        }
        {
            std::lock_guard<std::mutex> lock(g_punchMutex);
            g_touch.scene = g_fnr3Scene.load(std::memory_order_relaxed);
            const bool menu = g_fnr3Menu.load(std::memory_order_relaxed);
            if (g_touch.menu != menu && !g_touch.editing) // the buttons do not change while somebody arranges them
            {
                g_touch.menu = menu;
                std::fprintf(stderr, "[fnr3:android] %s buttons\n", menu ? "menu" : "fight");
            }
            const bool was = g_touch.editing;
            g_touch.frame(fingers, count, w, h, now);
            if (g_touch.editing != was)
                std::fprintf(stderr, "[fnr3:android] arranging the buttons %s\n", was ? "ends" : "starts");
        }
        if (g_touch.changed && !g_touch.editing)
        {
            g_touch.changed = false;
            const std::string text = g_touch.save();
            if (FILE *f = s_file ? std::fopen(s_file, "wb") : nullptr)
            {
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        }
        const fnr3touch::Look &look = g_touch.look();
        const bool editing = g_touch.editing;
        const uint16_t pressed = lengthen(g_touch.pressed, now);
        Stick sticks[2] = {g_touch.stick[0], g_touch.stick[1]};
        for (int s = 0; s < 2; ++s)
            lengthen(sticks[s], g_flick[s], now);
        g_buttons.store(pressed);
        g_sticks.store(axis(sticks[0].x) | axis(sticks[0].y) << 8 | axis(sticks[1].x) << 16 | static_cast<uint32_t>(axis(sticks[1].y)) << 24);

        const auto alpha = [](float a) { return static_cast<unsigned char>(std::min(255.0f, a * g_touch.opacity)); };
        const auto white = [&](float a) { return Color{255, 255, 255, alpha(a)}; };
        // The sheet of icons and outlines: 8 x 5 cells.
        static const Texture2D s_sheet = []()
        {
            Image image = LoadImageFromMemory(".png", fnr3touch::kIconSheet, static_cast<int>(sizeof(fnr3touch::kIconSheet)));
            Texture2D t = LoadTextureFromImage(image);
            UnloadImage(image);
            GenTextureMipmaps(&t);
            SetTextureFilter(t, TEXTURE_FILTER_TRILINEAR);
            return t;
        }();
        const float cell = static_cast<float>(s_sheet.width) / 8.0f;
        const auto cells = [&](float col, float row, float wide, float high, Vector2 c, float cw, float ch, Color color)
        { DrawTexturePro(s_sheet, {col * cell, row * cell, wide * cell, high * cell}, {c.x - cw * 0.5f, c.y - ch * 0.5f, cw, ch}, {0.0f, 0.0f}, 0.0f, color); };
        // a word from the sheet; tall: the height of its line; from the left when left is true, otherwise around x
        const auto word = [&](const char *t, float x, float y, float tall, Color color, bool left = false)
        {
            for (const fnr3touch::Word &k : fnr3touch::kWords)
                if (std::strcmp(k.text, t) == 0)
                {
                    const float ww = tall * k.w / 60.0f;
                    DrawTexturePro(s_sheet, {static_cast<float>(k.x), static_cast<float>(k.y), static_cast<float>(k.w), 60.0f},
                                   {left ? x : x - ww * 0.5f, y - tall * 0.5f, ww, tall}, {0.0f, 0.0f}, 0.0f, color);
                }
        };
        const Color shade{0, 0, 0, alpha(58)}; // a little darker inside, so white shows on a bright picture too
        const auto button = [&](bool round, Vector2 c, float bw, float bh, bool on)
        {
            constexpr float kRound = 132.0f / 125.0f, kWide = 264.0f / 258.0f, kHigh = 132.0f / 108.0f; // the cell is a little larger than the outline
            const float cw = bw * (round ? kRound : kWide), ch = bh * (round ? kRound : kHigh);
            cells(round ? 7.0f : 0.0f, round ? 1.0f : 3.0f, round ? 1.0f : 2.0f, 1.0f, c, cw, ch, on ? white(95) : shade);
            cells(round ? 6.0f : 0.0f, round ? 1.0f : 2.0f, round ? 1.0f : 2.0f, 1.0f, c, cw, ch, white(on ? 255 : 150));
        };
        for (int i = 0; i < look.count; ++i)
        {
            const fnr3touch::Control &b = look.controls[i];
            const bool hide = b.special == fnr3touch::HideKey;
            if (g_touch.hidden && !hide) // hidden buttons still work
                continue;
            const bool on = (g_touch.down >> i & 1u) != 0u || (pressed & b.mask) != 0u || (editing && g_touch.selected == i);
            const Vector2 c{fnr3touch::Touch::centre(b, w, h), b.y * h};
            const float bw = b.w * h, bh = b.h * h;
            button(b.round, c, bw, bh, on);
            const Color ink = white(on ? 255 : 205);
            if (b.icon != fnr3touch::NoIcon)
            {
                const int icon = hide && g_touch.hidden ? fnr3touch::EyeOff : b.icon;
                const float size = bh * (b.round ? (b.special != fnr3touch::NotSpecial || b.icon == fnr3touch::Bars ? 0.62f : 0.80f) : 0.86f);
                cells(static_cast<float>(icon % 8), static_cast<float>(icon / 8), 1.0f, 1.0f, c, size, size, ink);
                if (b.sign) // on the outline, at the bottom right
                {
                    const Vector2 at{c.x + bw * 0.40f, c.y + bh * 0.40f};
                    DrawCircleV(at, bh * 0.155f, Color{0, 0, 0, alpha(170)});
                    shape(b.sign, at, bh * 0.095f, ink);
                }
            }
            else if (b.sign)
                shape(b.sign, c, bw * 0.24f, ink);
            else
                word(b.name, c.x, c.y, bh * (bw < bh * 1.9f ? 0.52f : 0.60f), ink);
        }
        if (g_touch.hidden)
            return;
        if (look.arrows)
        {
            const Vector2 at{look.arrowsX * h, look.arrowsY * h};
            const float r = look.arrowsR * h;
            button(true, at, r * 1.9f, r * 1.9f, editing && g_touch.selected == fnr3touch::Touch::Arrows);
            constexpr uint16_t kArrows[4] = {PAD_UP, PAD_RIGHT, PAD_DOWN, PAD_LEFT};
            for (int i = 0; i < 4; ++i)
            {
                const float ux = i == 1 ? 1.0f : i == 3 ? -1.0f : 0.0f, uy = i == 0 ? -1.0f : i == 2 ? 1.0f : 0.0f;
                const Vector2 tip{at.x + ux * r * 0.78f, at.y + uy * r * 0.78f};
                const Vector2 a{at.x + ux * r * 0.42f + uy * r * 0.22f, at.y + uy * r * 0.42f - ux * r * 0.22f};
                const Vector2 b{at.x + ux * r * 0.42f - uy * r * 0.22f, at.y + uy * r * 0.42f + ux * r * 0.22f};
                DrawTriangle(tip, a, b, white((pressed & kArrows[i]) != 0u ? 255 : 205));
            }
        }
        for (int s = 0; s < look.sticks; ++s)
        {
            const Stick &k = g_touch.stick[s];
            const float r = look.stickR[s] * h;
            const bool on = k.finger >= 0 || (editing && g_touch.selected == fnr3touch::Touch::LeftStick + s);
            const Vector2 knob{k.cx + k.x * r * 0.6f, k.cy + k.y * r * 0.6f};
            cells(7.0f, 1.0f, 1.0f, 1.0f, {k.cx, k.cy}, r * 2.11f, r * 2.11f, Color{0, 0, 0, alpha(40)});
            cells(2.0f, 2.0f, 2.0f, 2.0f, {k.cx, k.cy}, r * 2.11f, r * 2.11f, white(on ? 190 : 110));
            button(true, knob, r * 0.9f, r * 0.9f, on);
            if (s && look.floating) // the punch stick
                cells(fnr3touch::StraightR, 0.0f, 1.0f, 1.0f, knob, r * 0.72f, r * 0.72f, white(on ? 255 : 190));
        }
        if (!editing)
            return;
        // The panel for arranging the buttons. It does not follow the opacity: it always has to be readable.
        const auto box = [&](const fnr3touch::Box &b) { return Rectangle{w * 0.5f + (b.x - b.w * 0.5f) * h, (b.y - b.h * 0.5f) * h, b.w * h, b.h * h}; };
        DrawRectangleRounded(box(fnr3touch::kPanel), 0.12f, 12, Color{12, 16, 26, 225});
        const Color plain{255, 255, 255, 235}, soft{200, 208, 224, 235};
        word("Drag a button to move it.", w * 0.5f, 0.310f * h, 0.044f * h, soft);
        word("Tap one to set its own size.", w * 0.5f, 0.355f * h, 0.044f * h, soft);
        const auto bar = [&](const fnr3touch::Box &b, const char *name, float part)
        {
            word(name, w * 0.5f - 0.455f * h, b.y * h, 0.046f * h, plain, true);
            const float x0 = w * 0.5f + (b.x - b.w * 0.45f) * h, long_ = b.w * 0.9f * h, y = b.y * h;
            part = std::min(1.0f, std::max(0.0f, part));
            DrawRectangleRounded({x0, y - 0.006f * h, long_, 0.012f * h}, 1.0f, 6, Color{255, 255, 255, 90});
            DrawRectangleRounded({x0, y - 0.006f * h, std::max(long_ * part, 0.012f * h), 0.012f * h}, 1.0f, 6, plain);
            cells(7.0f, 1.0f, 1.0f, 1.0f, {x0 + long_ * part, y}, 0.054f * h, 0.054f * h, WHITE);
        };
        bar(fnr3touch::kSizeBar, g_touch.selected == fnr3touch::Touch::Nothing ? "Size: all" : "Size: this one", (g_touch.size(g_touch.selected) - fnr3touch::kSmallest) / (fnr3touch::kLargest - fnr3touch::kSmallest));
        bar(fnr3touch::kClearBar, "Opacity", (g_touch.opacity - fnr3touch::kFaintest) / (fnr3touch::kClearest - fnr3touch::kFaintest));
        DrawRectangleRounded(box(fnr3touch::kResetKey), 0.4f, 10, Color{60, 72, 98, 255});
        DrawRectangleRounded(box(fnr3touch::kDoneKey), 0.4f, 10, Color{46, 125, 79, 255});
        word("Reset", w * 0.5f + fnr3touch::kResetKey.x * h, fnr3touch::kResetKey.y * h, 0.050f * h, WHITE);
        word("Done", w * 0.5f + fnr3touch::kDoneKey.x * h, fnr3touch::kDoneKey.y * h, 0.050f * h, WHITE);
    }

    uint16_t touchButtons() { return g_buttons.load(std::memory_order_relaxed); }
    uint32_t touchSticks()
    {
        const uint32_t sticks = g_sticks.load(std::memory_order_relaxed);
        float x = 0.0f, y = 0.0f;
        std::lock_guard<std::mutex> lock(g_punchMutex);
        if (!g_touch.punches.stick(nowMs(), x, y)) // FNR3-TOUCH: a punch button moves the right stick
            return sticks;
        return (sticks & 0xFFFFu) | static_cast<uint32_t>(axis(x)) << 16 | static_cast<uint32_t>(axis(y)) << 24;
    }

    void waitWhilePaused()
    {
        const int64_t alive = g_alive.load(std::memory_order_relaxed);
        if (alive == 0 || nowMs() - alive < 1500)
            return;
        std::fprintf(stderr, "[fnr3:android] in the background, the game waits\n");
        while (nowMs() - g_alive.load(std::memory_order_relaxed) >= 1500)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::fprintf(stderr, "[fnr3:android] back again\n");
    }
}
#endif

// FNR3-RUMBLE: the game's two motors go to the player's controller, never to the phone itself. The game's own Vibration option decides.
namespace
{
    std::atomic<uint32_t> g_motors{0u}; // small | large << 8
    std::atomic<int64_t> g_motorsAt{0};
    int64_t rumbleMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
#if defined(__ANDROID__)
    JavaVM *g_rumbleVm = nullptr;
    jclass g_rumbleClass = nullptr;
    std::atomic<jmethodID> g_rumbleMethod{nullptr};
    void sendRumble(uint8_t small, uint8_t large)
    {
        const jmethodID method = g_rumbleMethod.load();
        JNIEnv *env = nullptr;
        if (!method || (g_rumbleVm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK && g_rumbleVm->AttachCurrentThread(&env, nullptr) != JNI_OK))
            return;
        env->CallStaticVoidMethod(g_rumbleClass, method, static_cast<jint>(small), static_cast<jint>(large));
        if (env->ExceptionCheck())
            env->ExceptionClear();
    }
#elif defined(_WIN32)
    void sendRumble(uint8_t small, uint8_t large);
#else
    void sendRumble(uint8_t, uint8_t) {}
#endif
}
#if defined(_WIN32)
extern "C" __declspec(dllimport) void *__stdcall LoadLibraryA(const char *);
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
namespace
{
    // Controllers of the Xbox kind (XInput); raylib has no vibration on Windows.
    void sendRumble(uint8_t small, uint8_t large)
    {
        struct Motors
        {
            uint16_t left, right;
        };
        using SetState = unsigned long(__stdcall *)(unsigned long, Motors *);
        static const SetState s_set = []() -> SetState
        {
            void *lib = LoadLibraryA("xinput1_4.dll");
            if (!lib)
                lib = LoadLibraryA("xinput9_1_0.dll");
            return lib ? reinterpret_cast<SetState>(GetProcAddress(lib, "XInputSetState")) : nullptr;
        }();
        if (!s_set)
            return;
        Motors motors{static_cast<uint16_t>(large * 257u), static_cast<uint16_t>(small ? 0xB000u : 0u)};
        for (unsigned long i = 0; i < 4u; ++i) // the first one that is connected
            if (s_set(i, &motors) == 0u)
                break;
    }
}
#endif
void fnr3SetMotors(int port, uint8_t small, uint8_t large)
{
    if (port != 0)
        return;
    const uint32_t now = (small ? 1u : 0u) | static_cast<uint32_t>(large) << 8;
    if (g_motors.exchange(now, std::memory_order_relaxed) != now)
    {
        static const bool s_log = std::getenv("PS2X_PERF_LOG") != nullptr;
        static std::atomic<uint32_t> s_changes{0u};
        if (s_log && s_changes.fetch_add(1u) < 200u)
            std::fprintf(stderr, "[fnr3:rumble] small %u large %u\n", now & 1u, now >> 8);
    }
    g_motorsAt.store(rumbleMs(), std::memory_order_relaxed);
}
// Main loop, once per picture. A motor that is on is told so again now and then (on Android each order lasts one second), and
// one that the game has not mentioned for five seconds is switched off.
void fnr3RumbleFrame()
{
    static uint32_t s_sent = 0u;
    static int64_t s_at = 0;
    const int64_t now = rumbleMs();
    uint32_t want = g_motors.load(std::memory_order_relaxed);
    if (want != 0u && now - g_motorsAt.load(std::memory_order_relaxed) > 5000)
        want = 0u;
    if (want == s_sent && (want == 0u || now - s_at < 700))
        return;
    s_sent = want;
    s_at = now;
    sendRumble(static_cast<uint8_t>(want & 0xFFu), static_cast<uint8_t>(want >> 8));
}

#if defined(__ANDROID__)
extern "C" __attribute__((visibility("default"), used)) void Java_com_eli_fnr3port_GameActivity_nativeController(JNIEnv *env, jclass activity, jboolean connected)
{
    if (!g_rumbleMethod.load() && env->GetJavaVM(&g_rumbleVm) == JNI_OK) // FNR3-RUMBLE: the way back to the app
    {
        g_rumbleClass = static_cast<jclass>(env->NewGlobalRef(activity));
        const jmethodID method = env->GetStaticMethodID(activity, "rumble", "(II)V");
        if (env->ExceptionCheck())
            env->ExceptionClear();
        else
            g_rumbleMethod.store(method);
    }
    fnr3android::setController(connected != 0);
}
#endif

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
#if defined(__ANDROID__)
    const bool useGamepad = fnr3android::controller();
#else
    const bool useGamepad = IsGamepadAvailable(kGamepad);
#endif
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        // many controllers only report how far the lower triggers are pulled
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2) || GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_TRIGGER) > 0.3f)
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2) || GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_TRIGGER) > 0.3f)
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }
#if defined(__ANDROID__)
    else // FNR3-ANDROID
    {
        btns = static_cast<uint16_t>(~fnr3android::touchButtons());
        const uint32_t sticks = fnr3android::touchSticks();
        data[6] = static_cast<uint8_t>(sticks);
        data[7] = static_cast<uint8_t>(sticks >> 8);
        data[4] = static_cast<uint8_t>(sticks >> 16);
        data[5] = static_cast<uint8_t>(sticks >> 24);
    }
#else
    else
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT))
            clearBit(PAD_L2);
        if (IsKeyDown(KEY_RIGHT_SHIFT))
            clearBit(PAD_R2);
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }
#endif

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
