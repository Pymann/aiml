/* OS-level input (spec/44_0 §8.5) — feed mouse movements, clicks and keys into the
 * X server, not into our own process.
 *
 * Why next to input.post_*: post_* writes our own frame state and thereby tests
 * everything FROM the application boundary up.  What lies below — window focus,
 * window position, a foreign window on top — stays untouched and
 * untested.  XTEST starts one level deeper: the application cannot tell an event
 * produced this way from a real one.
 *
 * The price of this fidelity: the cursor is a GLOBAL resource.  A run moves
 * the real pointer of the session owner.  That is why such tests belong on a
 * display of their own (Xvfb), not on the working session — see spec/44_0 §8.5.
 *
 * Coordinates are ROOT coordinates (whole screen).  Widget areas from
 * .child_rect_* are WINDOW pixels, so the caller must add the window position
 * (engine.window_pos_x/y).  This conversion deliberately stays with the
 * caller: only the caller knows which window an area refers to. */

#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "os_input_runtime.h"
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

#if defined(__linux__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)

#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>

namespace {

Display* g_dpy      = nullptr;
bool     g_probed   = false;
bool     g_have_xtest = false;

/* Connection + XTEST check once, result remembered.  If the extension is missing,
 * everything stays a no-op instead of crashing: a scenario should be able to report
 * "not available", not abort. */
bool ensure_display() {
    bool ret_val{};
    if (g_probed) {
        ret_val = g_have_xtest;
    } else {
        g_probed = true;
        g_dpy = XOpenDisplay(nullptr);
        if (g_dpy == nullptr) {
            aiml::rt::err_print("[os_input] XOpenDisplay failed — no DISPLAY?\n");
            ret_val = false;
        } else {
            int32_t ev = 0;
            int32_t err = 0;
            int32_t major = 0;
            int32_t minor = 0;
            if (!XTestQueryExtension(g_dpy, &ev, &err, &major, &minor)) {
                aiml::rt::err_print("[os_input] XTEST extension not present\n");
                static_cast<void>(XCloseDisplay(g_dpy));
                g_dpy = nullptr;
                ret_val = false;
            } else {
                g_have_xtest = true;
                ret_val = true;
            }
        }
    }
    return ret_val;
}

/* aiml counts 0=left, 1=middle, 2=right (spec/44_0 §2.2); X11 counts
 * Button1=left, Button2=middle, Button3=right. */
/* spec/44_0 §2: the canonical order is 0=left, 1=RIGHT, 2=middle
 * (that of GLFW).  X11 numbers differently (Button2=middle, Button3=right), so
 * this adapter must convert — before, it passed 1 through as Button2 and an
 * `os_mouse_down(1)` produced a MIDDLE click where the spec says right. */
uint32_t x_button(int32_t btn) {
    switch (btn) {
        case 0:  return Button1;   /* links  */
        case 1:  return Button3;   /* rechts */
        case 2:  return Button2;   /* Mitte  */
        default: return 0;
    }
}

/* Key name (spec/44_0 §5) → KeySym.  Only what a scenario needs; everything
 * else is attempted via the name as a single character, so that "a".."z"/"0".."9"
 * work without a table. */
KeySym keysym_for(const char* name) {
    if (name == nullptr || *name == 0) { return NoSymbol; }
    struct { const char* n; KeySym k; } map[] = {
        {"Return", XK_Return}, {"Enter", XK_Return}, {"Escape", XK_Escape},
        {"Tab", XK_Tab}, {"Backspace", XK_BackSpace}, {"Delete", XK_Delete},
        {"Space", XK_space}, {"Left", XK_Left}, {"Right", XK_Right},
        {"Up", XK_Up}, {"Down", XK_Down}, {"Home", XK_Home}, {"End", XK_End},
        {"lctrl", XK_Control_L}, {"rctrl", XK_Control_R},
        {"lshift", XK_Shift_L},  {"rshift", XK_Shift_R},
        {"lalt", XK_Alt_L},      {"ralt", XK_Alt_R},
    };
    for (auto& m : map) { if (aiml::rt::str_compare(name, m.n) == 0) { return m.k; } }
    /* Einzelzeichen: XStringToKeysym kennt "a", "0", "comma", … */
    return XStringToKeysym(name);
}

/* ── text (spec/44_0 §8.5, 2026-11-29) ────────────────────────────────────────
 * One code point at a time.  Its KeySym: Latin-1 is the code point itself, everything else
 * 0x01000000 | cp (X11's Unicode KeySyms).  If the keyboard map has a keycode for it on level 0
 * or 1 (the latter with Shift), that one is pressed.  Otherwise a keycode without any KeySym is
 * borrowed and given this one (XChangeKeyboardMapping) — and it KEEPS it: the client reads the
 * mapping when it processes the event, which is after this call has returned, so putting it
 * back at once would turn the character into nothing.  That is why os_* belongs on a display
 * of its own (see the header).  A borrowed keycode serves the same KeySym again; when no free
 * keycode is left the oldest borrowed one is given the new KeySym. */
struct Borrow { KeyCode kc; KeySym ks; };
std::vector<Borrow> g_borrowed;
std::vector<KeyCode> g_spare;
bool g_spare_scanned = false;

void scan_spare() {
    if (!g_spare_scanned) {
        g_spare_scanned = true;
        int32_t lo = 0;
        int32_t hi = 0;
        static_cast<void>(XDisplayKeycodes(g_dpy, &lo, &hi));
        int32_t per = 0;
        KeySym* const map = XGetKeyboardMapping(g_dpy, static_cast<KeyCode>(lo), hi - lo + 1, &per);
        if (map != nullptr) {
            for (int32_t kc = lo; kc <= hi; ++kc) {
                bool empty = true;
                for (int32_t j = 0; j < per; ++j) { if (map[(kc - lo) * per + j] != NoSymbol) { empty = false; break; } }
                if (empty) { g_spare.push_back(static_cast<KeyCode>(kc)); }
            }
            static_cast<void>(XFree(map));
        }
    }
}

/* The keycode that produces `ks`, and whether Shift is needed.  0 = none could be made. */
KeyCode keycode_for(KeySym ks, bool& shift) {
    shift = false;
    const KeyCode kc = XKeysymToKeycode(g_dpy, ks);
    if (kc != 0) {
        int32_t per = 0;
        KeySym* const syms = XGetKeyboardMapping(g_dpy, kc, 1, &per);
        if (syms != nullptr) {
            const bool lvl0 = per > 0 && syms[0] == ks;
            const bool lvl1 = per > 1 && syms[1] == ks;
            static_cast<void>(XFree(syms));
            if (lvl0) { return kc; }
            if (lvl1) { shift = true; return kc; }
        }
    }
    for (const auto& b : g_borrowed) { if (b.ks == ks) { return b.kc; } }
    scan_spare();
    KeyCode use = 0;
    if (!g_spare.empty()) {
        use = g_spare.back();
        g_spare.pop_back();
    } else if (!g_borrowed.empty()) {
        use = g_borrowed.front().kc;                 // the oldest one
        g_borrowed.erase(g_borrowed.begin());
    } else {
        return 0;
    }
    std::array<KeySym, 2> both = {ks, ks};
    static_cast<void>(XChangeKeyboardMapping(g_dpy, use, 2, both.data(), 1));
    static_cast<void>(XSync(g_dpy, False));
    g_borrowed.push_back({use, ks});
    return use;
}

/* UTF-8 → code points; an invalid byte is skipped. */
std::vector<uint32_t> code_points(const char* s) {
    std::vector<uint32_t> out;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
    while (*p != 0) {
        uint32_t cp = 0;
        int32_t more = 0;
        if (*p < 0x80) { cp = *p; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; more = 1; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; more = 2; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; more = 3; }
        else { ++p; continue; }
        ++p;
        bool ok = true;
        for (int32_t i = 0; i < more; ++i) {
            if ((*p & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (*p & 0x3F);
            ++p;
        }
        if (ok) { out.push_back(cp); }
    }
    return out;
}

KeySym keysym_of(uint32_t cp) {
    if (cp == '\n' || cp == '\r') { return XK_Return; }
    if (cp == '\t') { return XK_Tab; }
    if ((cp >= 0x20 && cp <= 0x7E) || (cp >= 0xA0 && cp <= 0xFF)) { return static_cast<KeySym>(cp); }
    return static_cast<KeySym>((0x01000000U | cp));
}

} // namespace

extern "C" int32_t aiml_os_input_available(void) { return ensure_display() ? 1 : 0; }

/* spec/44_0 §8.5: `s` typed through the X server, Unicode included.  Returns the number of
 * characters sent (a character no keycode could be made for is left out and reported). */
extern "C" int32_t aiml_os_text(const char* s) {
    bool ready = s != nullptr;
    if (ready) { ready = ensure_display(); }
    if (!ready) { return 0; }
    const KeyCode shiftKc = XKeysymToKeycode(g_dpy, XK_Shift_L);
    int32_t sent = 0;
    for (uint32_t cp : code_points(s)) {
        bool shift = false;
        const KeyCode kc = keycode_for(keysym_of(cp), shift);
        if (kc == 0) { aiml::rt::err_print("[os_input] os_text: no keycode for U+%04X\n", cp); continue; }
        if (shift && shiftKc != '\0') { static_cast<void>(XTestFakeKeyEvent(g_dpy, shiftKc, True, 0)); }
        static_cast<void>(XTestFakeKeyEvent(g_dpy, kc, True, 0));
        static_cast<void>(XTestFakeKeyEvent(g_dpy, kc, False, 0));
        if (shift && shiftKc != '\0') { static_cast<void>(XTestFakeKeyEvent(g_dpy, shiftKc, False, 0)); }
        ++sent;
    }
    static_cast<void>(XFlush(g_dpy));
    return sent;
}

/* spec/44_0 §8.5: scroll through the X server — buttons 4/5 (vertical: dy > 0 is up, as in
 * input.post_scroll) and 6/7 (horizontal: dx > 0 is right), one click per whole step. */
extern "C" void aiml_os_scroll(float32_t dx, float32_t dy) {
    if (!ensure_display()) { return; }
    auto clicks = [](unsigned int button, int count) {
        for (int32_t i = 0; i < count; ++i) {
            static_cast<void>(XTestFakeButtonEvent(g_dpy, button, True, 0));
            static_cast<void>(XTestFakeButtonEvent(g_dpy, button, False, 0));
        }
    };
    const int32_t vy = static_cast<int>(std::lround(std::fabs(dy)));
    const int32_t vx = static_cast<int>(std::lround(std::fabs(dx)));
    if (dy > 0) { clicks(4, vy); } else if (dy < 0) { clicks(5, vy); } else {
        // No other case.
    }
    if (dx > 0) { clicks(6, vx); } else if (dx < 0) { clicks(7, vx); } else {
        // No other case.
    }
    static_cast<void>(XFlush(g_dpy));
}

extern "C" void aiml_os_mouse_move(int32_t root_x, int32_t root_y) {
    if (!ensure_display()) { return; }
    static_cast<void>(XTestFakeMotionEvent(g_dpy, -1 /* aktueller Screen */, static_cast<int>(root_x), static_cast<int>(root_y), 0));
    static_cast<void>(XFlush(g_dpy));
}

extern "C" void aiml_os_mouse_down(int32_t btn) {
    if (!ensure_display()) { return; }
    const uint32_t b = x_button(btn);
    if (b == 0) { return; }
    static_cast<void>(XTestFakeButtonEvent(g_dpy, b, True, 0));
    static_cast<void>(XFlush(g_dpy));
}

extern "C" void aiml_os_mouse_up(int32_t btn) {
    if (!ensure_display()) { return; }
    const uint32_t b = x_button(btn);
    if (b == 0) { return; }
    static_cast<void>(XTestFakeButtonEvent(g_dpy, b, False, 0));
    static_cast<void>(XFlush(g_dpy));
}

extern "C" void aiml_os_key_down(const char* name) {
    if (!ensure_display()) { return; }
    const KeySym ks = keysym_for(name);
    if (ks == NoSymbol) { aiml::rt::err_print("[os_input] unknown key '%s'\n", name != nullptr ? name : "(null)"); return; }
    const KeyCode kc = XKeysymToKeycode(g_dpy, ks);
    if (kc == 0) { aiml::rt::err_print("[os_input] no keycode mapping for '%s'\n", name); return; }
    static_cast<void>(XTestFakeKeyEvent(g_dpy, kc, True, 0));
    static_cast<void>(XFlush(g_dpy));
}

extern "C" void aiml_os_key_up(const char* name) {
    if (!ensure_display()) { return; }
    const KeySym ks = keysym_for(name);
    if (ks == NoSymbol) { return; }
    const KeyCode kc = XKeysymToKeycode(g_dpy, ks);
    if (kc == 0) { return; }
    static_cast<void>(XTestFakeKeyEvent(g_dpy, kc, False, 0));
    static_cast<void>(XFlush(g_dpy));
}

/* Where the pointer actually is — the cross-check that a movement
 * has arrived before clicking. */
extern "C" int32_t aiml_os_pointer_x(void) {
    if (!ensure_display()) { return -1; }
    Window root_ret{};
    Window child_ret{};
    int32_t rx = -1;
    int32_t ry = -1;
    int32_t wx = 0;
    int32_t wy = 0;
    uint32_t mask = 0;
    // False only means the pointer is on another screen; the root coordinates are still set.
    static_cast<void>(XQueryPointer(g_dpy, DefaultRootWindow(g_dpy), &root_ret, &child_ret,
                                    &rx, &ry, &wx, &wy, &mask));
    return static_cast<int32_t>(rx);
}

extern "C" int32_t aiml_os_pointer_y(void) {
    if (!ensure_display()) { return -1; }
    Window root_ret{};
    Window child_ret{};
    int32_t rx = 0;
    int32_t ry = -1;
    int32_t wx = 0;
    int32_t wy = 0;
    uint32_t mask = 0;
    // False only means the pointer is on another screen; the root coordinates are still set.
    static_cast<void>(XQueryPointer(g_dpy, DefaultRootWindow(g_dpy), &root_ret, &child_ret,
                                    &rx, &ry, &wx, &wy, &mask));
    return static_cast<int32_t>(ry);
}

#else /* no X11 (browser, Android, other platforms) */

extern "C" int32_t aiml_os_input_available(void) { return 0; }
extern "C" void    aiml_os_mouse_move(int32_t, int32_t) {}
extern "C" void    aiml_os_mouse_down(int32_t) {}
extern "C" void    aiml_os_mouse_up(int32_t) {}
extern "C" void    aiml_os_key_down(const char*) {}
extern "C" void    aiml_os_key_up(const char*) {}
extern "C" int32_t aiml_os_text(const char*) { return 0; }
extern "C" void    aiml_os_scroll(float, float) {}
extern "C" int32_t aiml_os_pointer_x(void) { return -1; }
extern "C" int32_t aiml_os_pointer_y(void) { return -1; }

#endif
