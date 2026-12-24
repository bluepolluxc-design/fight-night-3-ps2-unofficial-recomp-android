#pragma once
// FNR3-TOUCH: the touch controls without anything about drawing, so they can be tested on a PC as well.
// All lengths are in screen heights; x counts from the nearest edge of the screen. Used by ps2_pad.cpp.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>

namespace fnr3touch
{
    enum Layout { Punches = 0, PunchStick = 1, AllButtons = 2, Menu = 3, kLayouts = 4 }; // Menu: chosen by the game, not by the player
    enum Punch : int8_t { None = -1, LeftHook, RightHook, LeftStraight, RightStraight, LeftUpper, RightUpper };
    // our own icons, in the order of the picture in fnr3_icons.h
    enum Icon : int8_t { NoIcon = -1, HookL, HookR, StraightL, StraightR, UpperL, UpperR, Star, Shield, Grab, LeanMan, Swap, Bars, Eye, EyeOff, Sliders = 20, Heads = 28, ArmsUp = 32 };
    enum Special : uint16_t { NotSpecial = 0, HideKey = 1, EditKey = 2 };

    // PS2 buttons
    constexpr uint16_t L2 = 0x0100u, R2 = 0x0200u, L1 = 0x0400u, R1 = 0x0800u, TRIANGLE = 0x1000u, CIRCLE = 0x2000u, CROSS = 0x4000u, SQUARE = 0x8000u;
    constexpr uint16_t SELECT = 0x0001u, START = 0x0008u, UP = 0x0010u, RIGHT = 0x0020u, DOWN = 0x0040u, LEFT = 0x0080u;

    struct Control
    {
        uint16_t mask;
        int8_t punch;
        Icon icon;
        const char *name; // written when there is no icon
        uint16_t sign;    // the PS2 sign, small beside an icon (the menus need it)
        bool right, round;
        float x, y, w, h;
        Special special = NotSpecial;
    };

    constexpr Control kPunches[] = {
        {L1, None, LeanMan, nullptr, 0, false, false, 0.215f, 0.105f, 0.31f, 0.134f},
        {R1, None, Shield, nullptr, 0, true, false, 0.215f, 0.105f, 0.31f, 0.134f},
        {TRIANGLE, None, Grab, nullptr, TRIANGLE, false, true, 0.120f, 0.325f, 0.155f, 0.155f},
        {L2, None, Swap, nullptr, 0, false, true, 0.310f, 0.325f, 0.155f, 0.155f},
        {START, None, Bars, nullptr, 0, false, true, 0.470f, 0.075f, 0.092f, 0.092f},
        {0, None, Eye, nullptr, 0, true, true, 0.470f, 0.075f, 0.092f, 0.092f, HideKey},
        {0, None, Sliders, nullptr, 0, true, true, 0.580f, 0.075f, 0.092f, 0.092f, EditKey},
        {0, LeftHook, HookL, nullptr, 0, true, true, 0.325f, 0.290f, 0.190f, 0.190f},
        {0, RightHook, HookR, nullptr, 0, true, true, 0.115f, 0.290f, 0.190f, 0.190f},
        {0, LeftStraight, StraightL, nullptr, 0, true, true, 0.325f, 0.492f, 0.190f, 0.190f},
        {0, RightStraight, StraightR, nullptr, 0, true, true, 0.115f, 0.492f, 0.190f, 0.190f},
        {0, LeftUpper, UpperL, nullptr, 0, true, true, 0.325f, 0.694f, 0.190f, 0.190f},
        {0, RightUpper, UpperR, nullptr, 0, true, true, 0.115f, 0.694f, 0.190f, 0.190f},
        {CROSS, None, Star, nullptr, CROSS, true, true, 0.220f, 0.885f, 0.185f, 0.185f},
        // new ones go to the end: the player's own places are saved by number
        {CIRCLE, None, Heads, nullptr, CIRCLE, true, true, 0.415f, 0.905f, 0.140f, 0.140f}, // the illegal blow (head butt, elbow, ...)
        {SQUARE, None, ArmsUp, nullptr, SQUARE, false, true, 0.595f, 0.085f, 0.115f, 0.115f}, // the taunt
    };
    constexpr Control kPunchStick[] = {
        {L1, None, LeanMan, nullptr, 0, false, false, 0.215f, 0.105f, 0.31f, 0.134f},
        {R1, None, Shield, nullptr, 0, true, false, 0.215f, 0.105f, 0.31f, 0.134f},
        {TRIANGLE, None, Grab, nullptr, TRIANGLE, false, true, 0.120f, 0.325f, 0.155f, 0.155f},
        {L2, None, Swap, nullptr, 0, false, true, 0.310f, 0.325f, 0.155f, 0.155f},
        {START, None, Bars, nullptr, 0, false, true, 0.470f, 0.075f, 0.092f, 0.092f},
        {0, None, Eye, nullptr, 0, true, true, 0.470f, 0.075f, 0.092f, 0.092f, HideKey},
        {0, None, Sliders, nullptr, 0, true, true, 0.580f, 0.075f, 0.092f, 0.092f, EditKey},
        {CROSS, None, Star, nullptr, CROSS, true, true, 0.222f, 0.278f, 0.175f, 0.175f}, // above the other boxer's percentage (healing)
        {CIRCLE, None, Heads, nullptr, CIRCLE, true, true, 0.415f, 0.278f, 0.150f, 0.150f},
        {SQUARE, None, ArmsUp, nullptr, SQUARE, false, true, 0.595f, 0.085f, 0.115f, 0.115f},
    };
    constexpr Control kAllButtons[] = {
        {L1, None, NoIcon, "L1", 0, false, false, 0.115f, 0.085f, 0.17f, 0.105f},
        {L2, None, NoIcon, "L2", 0, false, false, 0.305f, 0.085f, 0.17f, 0.105f},
        {R1, None, NoIcon, "R1", 0, true, false, 0.115f, 0.085f, 0.17f, 0.105f},
        {R2, None, NoIcon, "R2", 0, true, false, 0.305f, 0.085f, 0.17f, 0.105f},
        {SELECT, None, NoIcon, "SELECT", 0, false, false, 0.21f, 0.567f, 0.18f, 0.072f},
        {START, None, NoIcon, "START", 0, true, false, 0.21f, 0.567f, 0.18f, 0.072f},
        {0, None, Eye, nullptr, 0, true, true, 0.470f, 0.075f, 0.092f, 0.092f, HideKey},
        {0, None, Sliders, nullptr, 0, true, true, 0.580f, 0.075f, 0.092f, 0.092f, EditKey},
        {TRIANGLE, None, NoIcon, nullptr, TRIANGLE, true, true, 0.21f, 0.225f, 0.130f, 0.130f},
        {CROSS, None, NoIcon, nullptr, CROSS, true, true, 0.21f, 0.455f, 0.130f, 0.130f},
        {SQUARE, None, NoIcon, nullptr, SQUARE, true, true, 0.325f, 0.34f, 0.130f, 0.130f},
        {CIRCLE, None, NoIcon, nullptr, CIRCLE, true, true, 0.095f, 0.34f, 0.130f, 0.130f},
    };
    // FNR3-MENU: in the game's menus. Its text is at the top left, in lists on the left and along the bottom, so the buttons stay at the
    // edges: arrows on the left, the four signs in one column on the right (the menus name them), the rest small at the top right.
    constexpr Control kMenu[] = {
        {START, None, NoIcon, "START", 0, true, false, 0.115f, 0.075f, 0.18f, 0.080f},
        {R1, None, NoIcon, "R1", 0, true, false, 0.265f, 0.075f, 0.105f, 0.080f},
        {L1, None, NoIcon, "L1", 0, true, false, 0.375f, 0.075f, 0.105f, 0.080f},
        {0, None, Eye, nullptr, 0, true, true, 0.480f, 0.075f, 0.092f, 0.092f, HideKey},
        {0, None, Sliders, nullptr, 0, true, true, 0.590f, 0.075f, 0.092f, 0.092f, EditKey},
        {CIRCLE, None, NoIcon, nullptr, CIRCLE, true, true, 0.125f, 0.320f, 0.115f, 0.115f},
        {SQUARE, None, NoIcon, nullptr, SQUARE, true, true, 0.125f, 0.455f, 0.115f, 0.115f},
        {TRIANGLE, None, NoIcon, nullptr, TRIANGLE, true, true, 0.125f, 0.605f, 0.140f, 0.140f},
        {CROSS, None, NoIcon, nullptr, CROSS, true, true, 0.125f, 0.790f, 0.180f, 0.180f},
    };
    constexpr float kArrowsX = 0.21f, kArrowsY = 0.34f, kArrowsR = 0.18f; // only with all buttons

    // One layout with the player's own changes. Places of controls: x from their own edge, as in the tables.
    struct Look
    {
        Control controls[16];
        int count;
        bool arrows;
        int sticks;    // 0: none, 1: the left one, 2: both
        bool floating; // a stick starts where the finger lands
        float stickX[2], stickY[2], stickR[2]; // left and right, x from its own edge
        float arrowsX, arrowsY, arrowsR;
    };
    template <int N>
    Look standard(const Control (&controls)[N], bool arrows, int sticks, bool floating, float x, float y, float r)
    {
        static_assert(N <= 16);
        Look l{{}, N, arrows, sticks, floating, {x, x}, {y, y}, {r, r}, kArrowsX, kArrowsY, kArrowsR};
        std::copy(std::begin(controls), std::end(controls), l.controls);
        return l;
    }
    inline Look standard(int layout)
    {
        if (layout == PunchStick)
            return standard(kPunchStick, false, 2, true, 0.222f, 0.725f, 0.185f);
        if (layout == AllButtons)
            return standard(kAllButtons, true, 2, false, 0.21f, 0.79f, 0.165f);
        if (layout == Menu)
        {
            Look l = standard(kMenu, true, 0, false, 0.21f, 0.79f, 0.165f);
            l.arrowsX = 0.145f;
            l.arrowsY = 0.700f;
            l.arrowsR = 0.135f;
            return l;
        }
        return standard(kPunches, false, 1, true, 0.222f, 0.725f, 0.185f);
    }

    // The panel in the middle of the screen while the player arranges the buttons; lengths in screen heights from the middle of the screen.
    struct Box
    {
        float x, y, w, h;
    };
    constexpr Box kPanel{0.0f, 0.5f, 0.98f, 0.46f}, kSizeBar{0.13f, 0.43f, 0.56f, 0.10f}, kClearBar{0.13f, 0.53f, 0.56f, 0.10f},
        kResetKey{-0.22f, 0.65f, 0.36f, 0.10f}, kDoneKey{0.22f, 0.65f, 0.36f, 0.10f};
    constexpr float kSmallest = 0.5f, kLargest = 1.7f, kFaintest = 0.15f, kClearest = 1.7f;

    // The right stick's way for each punch (seen in the game: straight up = straight, side then up = hook, down then up = uppercut).
    // Parts of 85 ms are two of the game's steps at 30 per second, so it sees each of them.
    struct PunchQueue
    {
        static constexpr int64_t kFirst = 85, kSecond = 135, kPause = 50;
        int8_t waiting[2] = {None, None};
        int8_t now = None;
        int64_t since = 0;

        static int64_t length(int p) { return (p == LeftStraight || p == RightStraight ? 0 : kFirst) + kSecond; }
        void add(int p, int64_t ms)
        {
            step(ms);
            if (now == None)
            {
                now = static_cast<int8_t>(p);
                since = ms;
            }
            else if (waiting[0] == None)
                waiting[0] = static_cast<int8_t>(p);
            else
                waiting[1] = static_cast<int8_t>(p); // the last one wins
        }
        void step(int64_t ms)
        {
            while (now != None && ms - since >= length(now) + kPause)
            {
                since += length(now) + kPause;
                now = waiting[0];
                waiting[0] = waiting[1];
                waiting[1] = None;
            }
        }
        // true: the stick is at x, y (-1..1)
        bool stick(int64_t ms, float &x, float &y)
        {
            step(ms);
            if (now == None || ms - since >= length(now))
                return false;
            const float side = now == LeftHook || now == LeftStraight || now == LeftUpper ? -1.0f : 1.0f;
            const bool straight = now == LeftStraight || now == RightStraight;
            const bool first = !straight && ms - since < kFirst;
            if (!first)
            {
                x = side * 0.77f;
                y = -1.0f;
            }
            else if (now == LeftHook || now == RightHook)
            {
                x = side;
                y = 0.0f;
            }
            else
            {
                x = side * 0.77f;
                y = 1.0f;
            }
            return true;
        }
    };

    struct Finger
    {
        int id;
        float x, y; // pixels
    };
    struct Stick
    {
        int finger = -1;
        float x = 0.0f, y = 0.0f;   // -1..1
        float cx = 0.0f, cy = 0.0f; // where it is now, pixels
    };

    class Touch
    {
    public:
        Layout layout = Punches;
        bool hidden = false;
        bool scene = false; // a ring scene: getting up and healing need the right stick, so the punch buttons make room for it
        bool menu = false;  // the game's menus: their own buttons, so its text can be read
        uint16_t pressed = 0u;
        uint32_t down = 0u; // controls with a finger on them, a bit each
        Stick stick[2];
        PunchQueue punches;

        // --- arranging the buttons
        enum : int { Nothing = -1, LeftStick = 100, RightStick = 101, Arrows = 102 };
        bool editing = false;
        bool changed = false;    // there is something to save
        int selected = Nothing;  // what the size bar changes; Nothing: everything
        float opacity = 1.0f;
        float sizeAll = 1.0f;    // only what the size bar shows for everything

        Touch() { resetAll(); }
        void resetAll()
        {
            for (int i = 0; i < kLayouts; ++i)
                looks[i] = standard(i);
            opacity = 1.0f;
            sizeAll = 1.0f;
        }
        const Look &look() const { return looks[shown()]; }

        // The size of one thing compared with the standard, or of everything.
        float size(int what) const
        {
            const Look &l = looks[shown()], d = standard(shown());
            if (what >= 0 && what < l.count)
                return l.controls[what].h / d.controls[what].h;
            if (what == LeftStick || what == RightStick)
                return l.stickR[what - LeftStick] / d.stickR[0];
            if (what == Arrows)
                return l.arrowsR / d.arrowsR;
            return shown() == Menu ? l.arrowsR / d.arrowsR : sizeAll;
        }

        // What the player changed, a line each. The number in front changes with the tables, so old places never land on the wrong button.
        static constexpr int kVersion = 1;
        std::string save() const
        {
            char line[96];
            std::snprintf(line, sizeof(line), "touch %d %.3f %.3f\n", kVersion, opacity, sizeAll);
            std::string out = line;
            for (int i = 0; i < kLayouts; ++i)
            {
                const Look &l = looks[i], d = standard(i);
                const auto put = [&](int what, float x, float y, float scale, float x0, float y0)
                {
                    if (x != x0 || y != y0 || scale != 1.0f)
                    {
                        std::snprintf(line, sizeof(line), "%d %d %.4f %.4f %.4f\n", i, what, x, y, scale);
                        out += line;
                    }
                };
                for (int k = 0; k < l.count; ++k)
                    put(k, l.controls[k].x, l.controls[k].y, l.controls[k].h / d.controls[k].h, d.controls[k].x, d.controls[k].y);
                for (int k = 0; k < 2; ++k)
                    put(LeftStick + k, l.stickX[k], l.stickY[k], l.stickR[k] / d.stickR[k], d.stickX[k], d.stickY[k]);
                put(Arrows, l.arrowsX, l.arrowsY, l.arrowsR / d.arrowsR, d.arrowsX, d.arrowsY);
            }
            return out;
        }
        void load(const char *text)
        {
            int version = 0, used = 0;
            float o = 1.0f, all = 1.0f;
            if (!text || std::sscanf(text, "touch %d %f %f%n", &version, &o, &all, &used) != 3 || version != kVersion)
                return;
            opacity = inside(o, kFaintest, kClearest);
            sizeAll = inside(all, kSmallest, kLargest);
            int i = 0, what = 0, n = 0;
            float x = 0.0f, y = 0.0f, scale = 1.0f;
            for (text += used; std::sscanf(text, "%d %d %f %f %f%n", &i, &what, &x, &y, &scale, &n) == 5; text += n)
                if (i >= 0 && i < kLayouts && x > -0.2f && x < 3.0f && y > -0.2f && y < 1.2f)
                {
                    place(looks[i], what, x, y);
                    resize(i, what, scale);
                }
        }

        void stopEditing()
        {
            if (editing)
                ignoreAll();
            editing = false;
            m_drag = kNoDrag;
        }

        // Somebody who chose all the PS2 buttons keeps them in the menus too.
        Layout shown() const { return menu && layout != AllButtons ? Menu : layout == Punches && scene ? PunchStick : layout; }
        static float centre(const Control &c, float w, float h) { return c.right ? w - c.x * h : c.x * h; }

        void frame(const Finger *fingers, int count, float w, float h, int64_t ms)
        {
            const Look &l = looks[shown()];
            if (m_shown != shown())
            {
                m_shown = shown();
                for (int k = 0; k < m_heldCount; ++k)
                    m_held[k].control = kIgnored; // a finger that is down does nothing with the new buttons until it is lifted
            }
            if (editing)
            {
                pressed = 0u;
                down = 0u;
                stick[0] = {};
                stick[1] = {};
                for (int s = 0; s < 2; ++s)
                {
                    stick[s].cx = s ? w - l.stickX[s] * h : l.stickX[s] * h;
                    stick[s].cy = l.stickY[s] * h;
                }
                edit(fingers, count, w, h);
                m_heldCount = 0;
                for (int i = 0; i < count && i < 16; ++i)
                    m_held[m_heldCount++] = {fingers[i].id, kIgnored};
                return;
            }
            Held held[16];
            int heldCount = 0;
            pressed = 0u;
            down = 0u;
            Stick before[2] = {stick[0], stick[1]};
            for (int s = 0; s < 2; ++s)
            {
                stick[s] = {};
                stick[s].cx = s ? w - l.stickX[s] * h : l.stickX[s] * h;
                stick[s].cy = l.stickY[s] * h;
            }
            for (int i = 0; i < count && i < 16; ++i)
            {
                const Finger &f = fingers[i];
                const Held *old = nullptr;
                for (int k = 0; k < m_heldCount; ++k)
                    if (m_held[k].id == f.id)
                        old = &m_held[k];
                // a finger that began on a stick stays there
                int s = -1;
                for (int k = 0; k < l.sticks; ++k)
                    if (old && before[k].finger == f.id)
                        s = k;
                if (s < 0 && old && old->control == kIgnored)
                {
                    held[heldCount++] = {f.id, kIgnored};
                    continue;
                }
                const int control = s < 0 ? at(l, f, w, h) : -1;
                if (s < 0 && control < 0 && !old)
                    s = stickAt(l, f, w, h);
                if (s >= 0 && stick[s].finger < 0)
                {
                    Stick &k = stick[s];
                    const float r = l.stickR[s] * h;
                    const bool fresh = before[s].finger != f.id;
                    if (l.floating)
                    {
                        k.cx = fresh ? inside(f.x, r, w - r) : before[s].cx;
                        k.cy = fresh ? inside(f.y, 0.0f, h - r) : before[s].cy;
                    }
                    k.finger = f.id;
                    k.x = (f.x - k.cx) / (r * 0.8f);
                    k.y = (f.y - k.cy) / (r * 0.8f);
                    const float length = std::hypot(k.x, k.y);
                    if (length > 1.0f)
                    {
                        k.x /= length;
                        k.y /= length;
                    }
                }
                else if (control >= 0)
                {
                    const Control &c = l.controls[control];
                    down |= 1u << control;
                    pressed |= c.mask;
                    if (!old || old->control != control) // the finger has just come here
                    {
                        if (c.punch != None)
                            punches.add(c.punch, ms);
                        if (c.special == HideKey && !old)
                            hidden = !hidden;
                        if (c.special == EditKey && !old && !hidden)
                        {
                            editing = true;
                            selected = Nothing;
                            m_drag = kNoDrag;
                            m_wait = true;
                        }
                    }
                }
                else if (l.arrows)
                    pressed |= arrows(l, f, h);
                held[heldCount++] = {f.id, control};
            }
            m_heldCount = heldCount;
            std::memcpy(m_held, held, sizeof(held));
        }

        Look looks[kLayouts];

    private:
        struct Held
        {
            int id, control;
        };
        static constexpr int kIgnored = -2;
        // what the finger moves while arranging: a control or stick, or one of these
        static constexpr int kNoDrag = -1, kSizeDrag = 200, kClearDrag = 201, kPanelDrag = 202;
        int m_drag = kNoDrag, m_finger = -1;
        bool m_wait = true; // the finger that opened the editor has to be lifted first
        float m_dx = 0.0f, m_dy = 0.0f;

        void ignoreAll()
        {
            for (int k = 0; k < m_heldCount; ++k)
                m_held[k].control = kIgnored;
        }

        static float *xOf(Look &l, int what) { return what >= 0 && what < l.count ? &l.controls[what].x : what == LeftStick || what == RightStick ? &l.stickX[what - LeftStick] : what == Arrows ? &l.arrowsX : nullptr; }
        static float *yOf(Look &l, int what) { return what >= 0 && what < l.count ? &l.controls[what].y : what == LeftStick || what == RightStick ? &l.stickY[what - LeftStick] : what == Arrows ? &l.arrowsY : nullptr; }
        static void place(Look &l, int what, float x, float y)
        {
            if (float *px = xOf(l, what))
            {
                *px = x;
                *yOf(l, what) = y;
            }
        }
        void resize(int layout, int what, float scale)
        {
            Look &l = looks[layout];
            const Look d = standard(layout);
            scale = inside(scale, kSmallest, kLargest);
            if (what >= 0 && what < l.count)
            {
                l.controls[what].w = d.controls[what].w * scale;
                l.controls[what].h = d.controls[what].h * scale;
            }
            else if (what == LeftStick || what == RightStick)
                l.stickR[what - LeftStick] = d.stickR[what - LeftStick] * scale;
            else if (what == Arrows)
                l.arrowsR = d.arrowsR * scale;
        }
        // Punch buttons and punch stick take turns during a fight (ring scenes), so what they share stays in the same place in both.
        void share(int layout, int what)
        {
            if (layout == AllButtons || layout == Menu)
                return;
            const int other = layout == Punches ? PunchStick : Punches;
            const Look &l = looks[layout];
            Look &o = looks[other];
            if (what == LeftStick)
            {
                o.stickX[0] = l.stickX[0];
                o.stickY[0] = l.stickY[0];
                o.stickR[0] = l.stickR[0];
            }
            const auto own = [](Icon i) { return i == Star || i == Heads; }; // these two have another place in each
            if (what < 0 || what >= l.count || own(l.controls[what].icon))
                return;
            const Control &c = l.controls[what];
            for (int k = 0; k < o.count; ++k)
                if (o.controls[k].icon == c.icon)
                {
                    o.controls[k].x = c.x;
                    o.controls[k].y = c.y;
                    o.controls[k].w = c.w;
                    o.controls[k].h = c.h;
                }
        }

        // Everything stays on the screen.
        static void keep(Look &l, int what, float w, float h)
        {
            const float half = what < l.count ? l.controls[what].w * 0.5f : what == Arrows ? l.arrowsR : l.stickR[what - LeftStick];
            const float tall = what < l.count ? l.controls[what].h * 0.5f : half;
            place(l, what, inside(*xOf(l, what), half, w / h - half), inside(*yOf(l, what), tall, 1.0f - tall));
        }

        static bool in(const Box &b, const Finger &f, float w, float h) { return std::fabs(f.x - (0.5f * w + b.x * h)) < b.w * h * 0.5f && std::fabs(f.y - b.y * h) < b.h * h * 0.5f; }

        void edit(const Finger *fingers, int count, float w, float h)
        {
            const int layout = shown();
            Look &l = looks[layout];
            const Finger *f = nullptr;
            for (int i = 0; i < count; ++i)
                if (m_drag != kNoDrag && fingers[i].id == m_finger)
                    f = &fingers[i];
            if (m_drag != kNoDrag && !f)
                m_drag = kNoDrag;
            if (count == 0)
                m_wait = false;
            if (m_drag == kNoDrag && count > 0 && !m_wait)
            {
                f = &fingers[0];
                m_finger = f->id;
                if (in(kPanel, *f, w, h))
                {
                    m_drag = in(kSizeBar, *f, w, h) ? kSizeDrag : in(kClearBar, *f, w, h) ? kClearDrag : kPanelDrag;
                    if (in(kDoneKey, *f, w, h))
                    {
                        editing = false;
                        changed = true;
                        m_wait = true;
                        return;
                    }
                    if (in(kResetKey, *f, w, h))
                    {
                        const Layout both[2] = {static_cast<Layout>(layout), layout == Punches ? PunchStick : layout == PunchStick ? Punches : static_cast<Layout>(layout)};
                        for (const Layout one : both)
                            looks[one] = standard(one);
                        opacity = 1.0f;
                        if (layout != Menu)
                            sizeAll = 1.0f;
                        selected = Nothing;
                        changed = true;
                    }
                }
                else
                {
                    int what = at(l, *f, w, h);
                    for (int s = 0; what < 0 && s < l.sticks; ++s)
                        if (std::hypot(f->x - (s ? w - l.stickX[s] * h : l.stickX[s] * h), f->y - l.stickY[s] * h) < l.stickR[s] * h)
                            what = LeftStick + s;
                    if (what < 0 && l.arrows && std::hypot(f->x - l.arrowsX * h, f->y - l.arrowsY * h) < l.arrowsR * h)
                        what = Arrows;
                    selected = what;
                    m_drag = what < 0 ? kPanelDrag : what;
                    if (what >= 0)
                    {
                        m_dx = *xOf(l, what) * h - (rightSide(l, what) ? w - f->x : f->x);
                        m_dy = *yOf(l, what) * h - f->y;
                    }
                }
            }
            if (!f || m_drag == kNoDrag || m_drag == kPanelDrag)
                return;
            if (m_drag == kSizeDrag || m_drag == kClearDrag)
            {
                const Box &bar = m_drag == kSizeDrag ? kSizeBar : kClearBar;
                const float part = inside((f->x - (0.5f * w + (bar.x - bar.w * 0.45f) * h)) / (bar.w * 0.9f * h), 0.0f, 1.0f);
                changed = true;
                if (m_drag == kClearDrag)
                {
                    opacity = kFaintest + part * (kClearest - kFaintest);
                    return;
                }
                const float scale = kSmallest + part * (kLargest - kSmallest);
                if (selected != Nothing)
                {
                    resize(layout, selected, scale);
                    keep(l, selected, w, h);
                    share(layout, selected);
                    return;
                }
                if (layout != Menu)
                    sizeAll = scale;
                for (int one = 0; one < kLayouts; ++one)
                    if (one == layout || (one <= PunchStick && layout <= PunchStick))
                    {
                        for (int k = 0; k < looks[one].count; ++k)
                        {
                            resize(one, k, scale);
                            keep(looks[one], k, w, h);
                        }
                        for (int k = LeftStick; k <= Arrows; ++k)
                        {
                            resize(one, k, scale);
                            keep(looks[one], k, w, h);
                        }
                    }
                return;
            }
            // Moving something.
            place(l, m_drag, ((rightSide(l, m_drag) ? w - f->x : f->x) + m_dx) / h, (f->y + m_dy) / h);
            keep(l, m_drag, w, h);
            share(layout, m_drag);
            changed = true;
        }
        static bool rightSide(const Look &l, int what) { return what == RightStick || (what >= 0 && what < l.count && l.controls[what].right); }

        Held m_held[16]{};
        int m_heldCount = 0;
        Layout m_shown = Punches;

        static float inside(float v, float low, float high) { return std::max(low, std::min(high, v)); }

        static int at(const Look &l, const Finger &f, float w, float h)
        {
            int best = -1;
            float nearest = 1.0f;
            for (int i = 0; i < l.count; ++i)
            {
                const Control &c = l.controls[i];
                const float dx = std::fabs(f.x - centre(c, w, h)) / (c.w * h * 0.54f), dy = std::fabs(f.y - c.y * h) / (c.h * h * 0.54f);
                const float d = c.round ? std::hypot(dx, dy) : std::max(dx, dy);
                if (d < nearest)
                {
                    nearest = d;
                    best = i;
                }
            }
            return best;
        }

        // Which stick a new finger takes hold of: near it, or with floating sticks anywhere low on its side.
        static int stickAt(const Look &l, const Finger &f, float w, float h)
        {
            for (int s = 0; s < l.sticks; ++s)
            {
                const float cx = s ? w - l.stickX[s] * h : l.stickX[s] * h;
                if (std::hypot(f.x - cx, f.y - l.stickY[s] * h) < l.stickR[s] * h * 1.12f)
                    return s;
                if (l.floating && f.y > (l.stickY[s] - 0.28f) * h && std::fabs(f.x - cx) < 0.38f * h)
                    return s;
            }
            return -1;
        }

        static uint16_t arrows(const Look &l, const Finger &f, float h)
        {
            const float dx = (f.x - l.arrowsX * h) / (l.arrowsR * h), dy = (f.y - l.arrowsY * h) / (l.arrowsR * h);
            uint16_t p = 0u;
            // without a stick below them the arrows also take a finger that lands beside them
            if (dx * dx + dy * dy < (l.sticks ? 1.2f : 4.0f) && dx * dx + dy * dy > 0.03f)
            {
                if (std::fabs(dx) > std::fabs(dy) * 0.45f)
                    p |= dx < 0.0f ? LEFT : RIGHT;
                if (std::fabs(dy) > std::fabs(dx) * 0.45f)
                    p |= dy < 0.0f ? UP : DOWN;
            }
            return p;
        }
    };
}
