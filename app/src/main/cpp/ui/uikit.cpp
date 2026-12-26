// Stage 6: a native, small UIKit. Guest apps that call UIApplicationMain get UIView,
// UILabel, UIButton, UIViewController, UIWindow, ... implemented here on top of the
// Objective-C runtime. Views are plain structs (isa first) so compiled subclasses get
// their ivars slid behind them. Drawing is a display list that the Android UI renders
// (see ui_host.h); touches arrive from Android as events for the guest thread.
//
// Not implemented: drawRect:/Core Graphics, images, table/scroll/collection views,
// gesture recognizers, navigation controllers, text input, Auto Layout, transforms.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../loader/runner.h"
#include "../objc/objc_internal.h"
#include "ui_host.h"
#include "nib.h"
#include "../analysis/plist.h"

namespace ilayer::objc::detail {
namespace {
namespace nib = ilayer::ui::nib;
namespace analysis = ilayer::analysis;

using ilayer::objc::Class;
using ilayer::objc::SEL;

struct Rect { double x, y, w, h; };
struct Point { double x, y; };
struct Size { double w, h; };

SEL S(const char* n) { return registerSelector(n); }
template <typename F>
void* P(F f) { return reinterpret_cast<void*>(f); }
bool B(uint32_t v) { return (v & 0xff) != 0; }

template <typename R = void*, typename... A>
R send(void* o, const char* name, A... a) {
    SEL s = S(name);
    return reinterpret_cast<R (*)(void*, SEL, A...)>(lookupForSendImp(o, s))(o, s, a...);
}
bool responds(void* o, const char* name) { return o && lookupMethod(*static_cast<Class*>(o), S(name)) != nullptr; }

void setObj(void** slot, void* v) {
    if (*slot == v) return;
    void* old = *slot;
    *slot = v ? retainObj(v) : nullptr;
    if (old) releaseObj(old);
}

// ------------------------------------------------------------ object layouts --

struct Color { Class isa; double r, g, b, a; };
struct Font { Class isa; double size; int32_t bold, pad; };
struct View {
    Class isa;
    Rect frame;
    double bx, by;
    View* superview;
    void** subs;
    int64_t nsubs, capsubs;
    void* bg;
    double alpha;
    int32_t hidden, tag, clips, interaction, needsLayout, autoresize;
    double radius, borderW;
    void* borderColor;
    void* layer;
};
struct Layer { Class isa; View* owner; };
struct Target { void* target; SEL action; uint64_t mask; };
struct Control : View {
    Target* targets;
    int64_t nt, capt;
    int32_t highlighted, enabled, selected, pad;
};
struct Button : Control {
    void* titles[2];
    void* colors[2];
    void* label;  // UILabel used for drawing and exposed as titleLabel
    int64_t type;
};
struct Label : View {
    void* text;
    void* font;
    void* color;
    int64_t align, lines;
};
struct Window : View {
    void* root;
    int32_t key, visible;
};
struct VC { Class isa; void* view; void* title; int32_t loaded, pad; void* nav; void* presented; void* presenting; void* navItem; };
struct Scroll : View { double cw, ch; };
struct Gesture { Class isa; void* target; SEL action; View* view; int64_t taps; int64_t state; };
struct Nav : VC { void* stack; void* bar; void* content; void* titleLabel; void* backBtn; void* leftBtn; void* rightBtn; void* leftCustom; void* rightCustom; int32_t barHidden, pad2; };
struct AlertAction { Class isa; void* title; void* handler; int64_t style; };
struct Alert : VC { void* message; void* actions; int64_t style; };
struct App { Class isa; void* delegate; Window* keyWindow; };
struct Touch { Class isa; double x, y; View* view; int64_t phase; };
struct Timer { Class isa; double interval; void* target; SEL sel; void* userInfo; void* block; int32_t repeats, valid; };

Class gBarItem, gNavItem, gScrollV, gImageView, gGesture, gTapGesture, gNavVC, gAlertVC, gAlertAction, gColor, gFont, gView, gLabel, gControl, gButton, gWindow, gVC, gApp, gScreen, gTouch, gEvent, gLayer, gTimer, gDevice;
View* V(void* o) { return static_cast<View*>(o); }

// ------------------------------------------------------------------- host state --

struct Task {
    int64_t due;
    uint64_t seq;
    std::function<void()> fn;
};
struct Event { int kind; int phase; double x, y; };  // kind 0 touch

struct Host {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable frameCv;
    std::deque<Event> events;
    std::vector<Task> tasks;
    uint64_t taskSeq = 0;
    bool quit = false, running = false;
    int quitCode = 0;
    std::vector<uint8_t> frame;
    uint64_t seq = 0;
    double widthPt = 390, heightPt = 844, scale = 3;
};
Host& H() { static Host h; return h; }

int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void postTask(double delaySec, std::function<void()> fn) {
    Host& h = H();
    {
        std::lock_guard<std::mutex> lk(h.mu);
        h.tasks.push_back({nowNs() + static_cast<int64_t>(std::max(0.0, delaySec) * 1e9), h.taskSeq++, std::move(fn)});
    }
    h.cv.notify_all();
}

std::vector<std::pair<View*, Gesture*>> gGestures;  // gesture recognizers per view (retained)
std::vector<View*> gWindows;  // visible windows, back to front (retained)
App* gAppObj = nullptr;
void* gTouchView = nullptr;
void* gEventObj = nullptr;
void* gCurTouches = nullptr;  // the touches of the event being delivered (UIEvent allTouches)

// -------------------------------------------------------------------- UIColor --

Color* newColor(Class cls, double r, double g, double b, double a) {
    Color* c = static_cast<Color*>(allocInstance(cls));
    c->r = r; c->g = g; c->b = b; c->a = a;
    return c;
}
void* retColor(double r, double g, double b, double a) { return autoreleaseObj(newColor(gColor, r, g, b, a)); }

uint32_t argbOf(void* color, double alphaMul) {
    if (!color) return 0;
    const Color* c = static_cast<Color*>(color);
    auto q = [](double v) { return static_cast<uint32_t>(std::lround(std::min(1.0, std::max(0.0, v)) * 255.0)); };
    return (q(c->a * alphaMul) << 24) | (q(c->r) << 16) | (q(c->g) << 8) | q(c->b);
}

struct NamedColor { const char* name; double r, g, b, a; };
const NamedColor kColors[] = {
    {"whiteColor", 1, 1, 1, 1},       {"blackColor", 0, 0, 0, 1},       {"redColor", 1, 0, 0, 1},
    {"greenColor", 0, 1, 0, 1},       {"blueColor", 0, 0, 1, 1},        {"yellowColor", 1, 1, 0, 1},
    {"orangeColor", 1, 0.5, 0, 1},    {"purpleColor", 0.5, 0, 0.5, 1},  {"brownColor", 0.6, 0.4, 0.2, 1},
    {"cyanColor", 0, 1, 1, 1},        {"magentaColor", 1, 0, 1, 1},     {"grayColor", 0.5, 0.5, 0.5, 1},
    {"lightGrayColor", 2.0 / 3, 2.0 / 3, 2.0 / 3, 1}, {"darkGrayColor", 1.0 / 3, 1.0 / 3, 1.0 / 3, 1},
    {"clearColor", 0, 0, 0, 0},
    {"systemBlueColor", 0, 122 / 255.0, 1, 1},        {"systemRedColor", 1, 59 / 255.0, 48 / 255.0, 1},
    {"systemGreenColor", 76 / 255.0, 217 / 255.0, 100 / 255.0, 1}, {"systemOrangeColor", 1, 149 / 255.0, 0, 1},
    {"systemYellowColor", 1, 204 / 255.0, 0, 1},      {"systemPinkColor", 1, 45 / 255.0, 85 / 255.0, 1},
    {"systemPurpleColor", 88 / 255.0, 86 / 255.0, 214 / 255.0, 1}, {"systemTealColor", 90 / 255.0, 200 / 255.0, 250 / 255.0, 1},
    {"systemGrayColor", 142 / 255.0, 142 / 255.0, 147 / 255.0, 1}, {"lightTextColor", 1, 1, 1, 0.6},
    {"darkTextColor", 0, 0, 0, 1},    {"groupTableViewBackgroundColor", 0.937, 0.937, 0.957, 1},
};
constexpr size_t kNumColors = sizeof(kColors) / sizeof(kColors[0]);
template <size_t I>
void* colorGetter(void*, SEL) { return retColor(kColors[I].r, kColors[I].g, kColors[I].b, kColors[I].a); }
template <size_t I>
void registerColorGetters(Class meta) {
    addNativeClassMethod(meta, kColors[I].name, P(&colorGetter<I>));
    if constexpr (I + 1 < kNumColors) registerColorGetters<I + 1>(meta);
}

extern "C" {
void* col_rgba(void*, SEL, double r, double g, double b, double a) { return retColor(r, g, b, a); }
void* col_white(void*, SEL, double w, double a) { return retColor(w, w, w, a); }
void* col_self(void* c, SEL) { return c; }
double col_alpha(void* c, SEL) { return static_cast<Color*>(c)->a; }
void* col_withAlpha(void* c, SEL, double a) { Color* o = static_cast<Color*>(c); return retColor(o->r, o->g, o->b, a); }
}

// --------------------------------------------------------------------- UIFont --

Font* newFont(double size, bool bold) {
    Font* f = static_cast<Font*>(allocInstance(gFont));
    f->size = size > 0 ? size : 17;
    f->bold = bold;
    return f;
}
extern "C" {
double font_sysSize(void*, SEL) { return 17.0; }
void* font_system(void*, SEL, double s) { return autoreleaseObj(newFont(s, false)); }
void* font_bold(void*, SEL, double s) { return autoreleaseObj(newFont(s, true)); }
void* font_weight(void*, SEL, double s, double w) { return autoreleaseObj(newFont(s, w >= 0.3)); }
void* font_named(void*, SEL, void* name, double s) {
    const std::string n = nsStringValue(name);
    return autoreleaseObj(newFont(s, n.find("Bold") != std::string::npos || n.find("Heavy") != std::string::npos));
}
void* font_preferred(void*, SEL, void*) { return autoreleaseObj(newFont(17, false)); }
double font_size(void* f, SEL) { return static_cast<Font*>(f)->size; }
double font_lineHeight(void* f, SEL) { return std::ceil(static_cast<Font*>(f)->size * 1.2); }
}

// ----------------------------------------------------------- text measurement --

double textWidth(const std::string& s, double size, bool bold) {
    double w = 0;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) { n = 4; cp = c & 7; } else if (c >= 0xE0) { n = 3; cp = c & 15; } else if (c >= 0xC0) { n = 2; cp = c & 31; }
        for (size_t k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 63);
        i += n;
        if (cp < 0x80) w += size * (bold ? 0.58 : 0.55);
        else if (cp >= 0x2E80 || cp >= 0x1F000) w += size;
        else w += size * 0.6;
    }
    return w;
}

Size labelFit(Label* l, double maxW) {
    const Font* f = static_cast<Font*>(l->font);
    const double size = f ? f->size : 17;
    const std::string t = nsStringValue(l->text);
    const double lineH = std::ceil(size * 1.2);
    if (t.empty()) return {0, 0};
    double tw = textWidth(t, size, f && f->bold);
    if (l->lines == 1 || maxW <= 0 || tw <= maxW) return {std::ceil(tw), lineH};
    int64_t n = static_cast<int64_t>(std::ceil(tw / maxW));
    if (l->lines > 0) n = std::min<int64_t>(n, l->lines);
    return {maxW, lineH * static_cast<double>(n)};
}

// ----------------------------------------------------------------------- UIView --

void markLayout(View* v) { v->needsLayout = 1; }

void applyDefaults(View* v) {
    v->alpha = 1;
    v->interaction = 1;
    v->needsLayout = 1;
    Class c = v->isa;
    if (isKindOf(v, gLabel)) {
        Label* l = static_cast<Label*>(v);
        v->interaction = 0;
        if (!l->font) l->font = retainObj(newFont(17, false));
        if (!l->color) l->color = retainObj(newColor(gColor, 0, 0, 0, 1));
        l->lines = 1;
    }
    if (isKindOf(v, gControl)) static_cast<Control*>(v)->enabled = 1;
    if (gImageView && isKindOf(v, gImageView)) v->interaction = 0;
    if (gScrollV && isKindOf(v, gScrollV)) v->clips = 1;
    if (isKindOf(v, gButton)) {
        Button* b = static_cast<Button*>(v);
        Label* l = static_cast<Label*>(allocInstance(gLabel));
        applyDefaults(l);
        setObj(&l->font, newFont(15, false));
        l->align = 1;
        b->label = l;
        b->colors[0] = retainObj(newColor(gColor, 0, 122 / 255.0, 1, 1));
        b->colors[1] = nullptr;
    }
    (void)c;
}

void setFrameInternal(View* v, Rect nf) {
    const Rect old = v->frame;
    v->frame = nf;
    if (old.w != nf.w || old.h != nf.h) {
        markLayout(v);
        for (int64_t i = 0; i < v->nsubs; ++i) {
            View* c = V(v->subs[i]);
            const int m = c->autoresize;
            if (!m) continue;
            Rect r = c->frame;
            const double dw = nf.w - old.w, dh = nf.h - old.h;
            if (int fx = ((m & 1) ? 1 : 0) + ((m & 2) ? 1 : 0) + ((m & 4) ? 1 : 0)) {
                const double e = dw / fx;
                if (m & 1) r.x += e;
                if (m & 2) r.w += e;
            }
            if (int fy = ((m & 8) ? 1 : 0) + ((m & 16) ? 1 : 0) + ((m & 32) ? 1 : 0)) {
                const double e = dh / fy;
                if (m & 8) r.y += e;
                if (m & 16) r.h += e;
            }
            setFrameInternal(c, r);
        }
    }
}

void removeSub(View* c) {
    View* p = c->superview;
    if (!p) return;
    for (int64_t i = 0; i < p->nsubs; ++i) {
        if (p->subs[i] == c) {
            std::memmove(&p->subs[i], &p->subs[i + 1], static_cast<size_t>(p->nsubs - i - 1) * sizeof(void*));
            --p->nsubs;
            break;
        }
    }
    c->superview = nullptr;
    markLayout(p);
    autoreleaseObj(c);  // drops the parent's reference without freeing under the caller's feet
}
void insertSub(View* p, View* c, int64_t idx) {
    if (!c || !isKindOf(c, gView)) return;  // stubs of unimplemented view classes are not views
    if (c->superview) removeSub(c);
    if (p->nsubs + 1 > p->capsubs) {
        p->capsubs = p->capsubs ? p->capsubs * 2 : 8;
        p->subs = static_cast<void**>(std::realloc(p->subs, static_cast<size_t>(p->capsubs) * sizeof(void*)));
    }
    if (idx < 0 || idx > p->nsubs) idx = p->nsubs;
    std::memmove(&p->subs[idx + 1], &p->subs[idx], static_cast<size_t>(p->nsubs - idx) * sizeof(void*));
    p->subs[idx] = retainObj(c);
    ++p->nsubs;
    c->superview = p;
    markLayout(p);
    markLayout(c);
    send(c, "didMoveToSuperview");
}
int64_t indexOfSub(View* p, void* c) {
    for (int64_t i = 0; i < p->nsubs; ++i) if (p->subs[i] == c) return i;
    return -1;
}

Point absOrigin(View* v) {
    Point o{0, 0};
    for (View* c = v; c; c = c->superview) {
        o.x += c->frame.x;
        o.y += c->frame.y;
        if (c->superview) { o.x -= c->superview->bx; o.y -= c->superview->by; }
    }
    return o;
}

extern "C" {
void* view_init(void* self, SEL) { applyDefaults(V(self)); return self; }
void* view_initWithFrame(void* self, SEL, Rect f) { applyDefaults(V(self)); V(self)->frame = f; return self; }
void view_dealloc(void* self, SEL) {
    View* v = V(self);
    for (size_t i = 0; i < gGestures.size();) {
        if (gGestures[i].first == v) { gGestures[i].second->view = nullptr; releaseObj(gGestures[i].second); gGestures.erase(gGestures.begin() + static_cast<long>(i)); }
        else ++i;
    }
    for (int64_t i = 0; i < v->nsubs; ++i) { V(v->subs[i])->superview = nullptr; releaseObj(v->subs[i]); }
    std::free(v->subs);
    v->subs = nullptr;
    v->nsubs = 0;
    setObj(&v->bg, nullptr);
    setObj(&v->borderColor, nullptr);
    if (v->layer) { static_cast<Layer*>(v->layer)->owner = nullptr; releaseObj(v->layer); v->layer = nullptr; }
    if (isKindOf(self, gLabel)) {
        Label* l = static_cast<Label*>(self);
        setObj(&l->text, nullptr); setObj(&l->font, nullptr); setObj(&l->color, nullptr);
    }
    if (isKindOf(self, gControl)) { std::free(static_cast<Control*>(self)->targets); static_cast<Control*>(self)->targets = nullptr; }
    if (isKindOf(self, gButton)) {
        Button* b = static_cast<Button*>(self);
        for (int i = 0; i < 2; ++i) { setObj(&b->titles[i], nullptr); setObj(&b->colors[i], nullptr); }
        setObj(&b->label, nullptr);
    }
    if (isKindOf(self, gWindow)) setObj(&static_cast<Window*>(self)->root, nullptr);
    nsobjectDealloc(self);
}
Rect view_frame(void* s, SEL) { return V(s)->frame; }
void view_setFrame(void* s, SEL, Rect f) { setFrameInternal(V(s), f); }
Rect view_bounds(void* s, SEL) { return {V(s)->bx, V(s)->by, V(s)->frame.w, V(s)->frame.h}; }
void view_setBounds(void* s, SEL, Rect b) {
    View* v = V(s);
    v->bx = b.x; v->by = b.y;
    setFrameInternal(v, {v->frame.x, v->frame.y, b.w, b.h});
}
Point view_center(void* s, SEL) { View* v = V(s); return {v->frame.x + v->frame.w / 2, v->frame.y + v->frame.h / 2}; }
void view_setCenter(void* s, SEL, Point c) { View* v = V(s); v->frame.x = c.x - v->frame.w / 2; v->frame.y = c.y - v->frame.h / 2; }
void* view_bg(void* s, SEL) { return V(s)->bg; }
void view_setBg(void* s, SEL, void* c) { setObj(&V(s)->bg, c); }
double view_alpha(void* s, SEL) { return V(s)->alpha; }
void view_setAlpha(void* s, SEL, double a) { V(s)->alpha = a; }
int view_isHidden(void* s, SEL) { return V(s)->hidden; }
void view_setHidden(void* s, SEL, uint32_t h) {
    V(s)->hidden = B(h);
    if (isKindOf(s, gWindow)) {
        auto it = std::find(gWindows.begin(), gWindows.end(), V(s));
        if (!B(h) && it == gWindows.end()) { gWindows.push_back(V(s)); retainObj(s); }
        if (B(h) && it != gWindows.end()) { gWindows.erase(it); releaseObj(s); }
    }
}
long view_tag(void* s, SEL) { return V(s)->tag; }
void view_setTag(void* s, SEL, long t) { V(s)->tag = static_cast<int32_t>(t); }
int view_clips(void* s, SEL) { return V(s)->clips; }
void view_setClips(void* s, SEL, uint32_t c) { V(s)->clips = B(c); }
int view_interaction(void* s, SEL) { return V(s)->interaction; }
void view_setInteraction(void* s, SEL, uint32_t c) { V(s)->interaction = B(c); }
void view_setAutoresize(void* s, SEL, unsigned long m) { V(s)->autoresize = static_cast<int32_t>(m); }
unsigned long view_autoresize(void* s, SEL) { return static_cast<unsigned long>(V(s)->autoresize); }
void view_noop(void*, SEL) {}
void view_noopArg(void*, SEL, void*) {}
void view_noopInt(void*, SEL, long) {}
void view_noopDouble(void*, SEL, double) {}
void* view_superview(void* s, SEL) { return V(s)->superview; }
void* view_subviews(void* s, SEL) {
    View* v = V(s);
    return nsArrayMake(std::vector<void*>(v->subs, v->subs + v->nsubs));
}
void* view_window(void* s, SEL) {
    for (View* v = V(s); v; v = v->superview) if (isKindOf(v, gWindow)) return v;
    return nullptr;
}
void view_addSubview(void* s, SEL, void* c) { insertSub(V(s), V(c), -1); }
void view_removeFromSuperview(void* s, SEL) { removeSub(V(s)); }
void view_insertAt(void* s, SEL, void* c, long i) { insertSub(V(s), V(c), i); }
void view_insertAbove(void* s, SEL, void* c, void* ref) {
    const int64_t i = indexOfSub(V(s), ref);
    insertSub(V(s), V(c), i < 0 ? -1 : i + 1);
}
void view_insertBelow(void* s, SEL, void* c, void* ref) {
    const int64_t i = indexOfSub(V(s), ref);
    insertSub(V(s), V(c), i < 0 ? 0 : i);
}
void view_toFront(void* s, SEL, void* c) {
    if (indexOfSub(V(s), c) < 0) return;
    retainObj(c);
    removeSub(V(c));
    insertSub(V(s), V(c), -1);
    releaseObj(c);
}
void view_toBack(void* s, SEL, void* c) {
    if (indexOfSub(V(s), c) < 0) return;
    retainObj(c);
    removeSub(V(c));
    insertSub(V(s), V(c), 0);
    releaseObj(c);
}
void* view_viewWithTag(void* s, SEL, long t) {
    View* v = V(s);
    if (v->tag == t) return v;
    for (int64_t i = 0; i < v->nsubs; ++i)
        if (void* r = view_viewWithTag(v->subs[i], nullptr, t)) return r;
    return nullptr;
}
void view_setNeedsLayout(void* s, SEL) { markLayout(V(s)); }
void view_layoutIfNeeded(void* s, SEL) {
    View* v = V(s);
    if (v->needsLayout) { v->needsLayout = 0; send(v, "layoutSubviews"); }
}
Size view_sizeThatFits(void* s, SEL, Size);
void view_sizeToFit(void* s, SEL) {
    View* v = V(s);
    Size z = send<Size>(v, "sizeThatFits:", Size{v->frame.w, v->frame.h});
    setFrameInternal(v, {v->frame.x, v->frame.y, z.w, z.h});
}
Size view_sizeThatFits(void* s, SEL, Size) { return {V(s)->frame.w, V(s)->frame.h}; }
Point view_convertTo(void* s, SEL, Point p, void* to) {
    Point a = absOrigin(V(s)), b = to ? absOrigin(V(to)) : Point{0, 0};
    return {p.x + a.x - b.x, p.y + a.y - b.y};
}
Point view_convertFrom(void* s, SEL, Point p, void* from) {
    Point a = from ? absOrigin(V(from)) : Point{0, 0}, b = absOrigin(V(s));
    return {p.x + a.x - b.x, p.y + a.y - b.y};
}
int view_pointInside(void* s, SEL, Point p, void*) {
    View* v = V(s);
    return p.x >= v->bx && p.y >= v->by && p.x < v->bx + v->frame.w && p.y < v->by + v->frame.h;
}
void* view_hitTest(void* s, SEL, Point p, void* ev) {
    View* v = V(s);
    if (v->hidden || !v->interaction || v->alpha < 0.01) return nullptr;
    if (!send<int>(v, "pointInside:withEvent:", p, ev)) return nullptr;
    for (int64_t i = v->nsubs; i-- > 0;) {
        View* c = V(v->subs[i]);
        Point cp{p.x + v->bx - c->frame.x, p.y + v->by - c->frame.y};
        if (void* r = send<void*>(c, "hitTest:withEvent:", cp, ev)) return r;
    }
    return v;
}
// Default touch handling forwards to the superview (the next responder).
void view_touchesBegan(void* s, SEL, void* t, void* e) { if (V(s)->superview) send(V(s)->superview, "touchesBegan:withEvent:", t, e); }
void view_touchesMoved(void* s, SEL, void* t, void* e) { if (V(s)->superview) send(V(s)->superview, "touchesMoved:withEvent:", t, e); }
void view_touchesEnded(void* s, SEL, void* t, void* e) { if (V(s)->superview) send(V(s)->superview, "touchesEnded:withEvent:", t, e); }
void view_touchesCancelled(void* s, SEL, void* t, void* e) { if (V(s)->superview) send(V(s)->superview, "touchesCancelled:withEvent:", t, e); }

// animations run instantly
void* anim_block(void* blk) { return blk; }
void callBlock(void* blk) { if (blk) reinterpret_cast<void (*)(void*)>(*reinterpret_cast<void**>(static_cast<char*>(blk) + 16))(blk); }
void callBlockBool(void* blk, int v) { if (blk) reinterpret_cast<void (*)(void*, int)>(*reinterpret_cast<void**>(static_cast<char*>(blk) + 16))(blk, v); }
void view_animate1(void*, SEL, double, void* anim) { callBlock(anim); }
void view_animate2(void*, SEL, double, void* anim, void* done) { callBlock(anim); callBlockBool(done, 1); }
void view_animate4(void*, SEL, double, double, unsigned long, void* anim, void* done) { callBlock(anim); callBlockBool(done, 1); }

// ----------------------------------------------------------------------- CALayer --

void* view_layer(void* s, SEL) {
    View* v = V(s);
    if (!v->layer) { Layer* l = static_cast<Layer*>(allocInstance(gLayer)); l->owner = v; v->layer = l; }
    return v->layer;
}
double layer_radius(void* l, SEL) { return static_cast<Layer*>(l)->owner ? static_cast<Layer*>(l)->owner->radius : 0; }
void layer_setRadius(void* l, SEL, double r) { if (View* v = static_cast<Layer*>(l)->owner) v->radius = r; }
double layer_borderW(void* l, SEL) { return static_cast<Layer*>(l)->owner ? static_cast<Layer*>(l)->owner->borderW : 0; }
void layer_setBorderW(void* l, SEL, double w) { if (View* v = static_cast<Layer*>(l)->owner) v->borderW = w; }
void* layer_borderColor(void* l, SEL) { return static_cast<Layer*>(l)->owner ? static_cast<Layer*>(l)->owner->borderColor : nullptr; }
void layer_setBorderColor(void* l, SEL, void* c) { if (View* v = static_cast<Layer*>(l)->owner) setObj(&v->borderColor, c); }
int layer_masks(void* l, SEL) { return static_cast<Layer*>(l)->owner ? static_cast<Layer*>(l)->owner->clips : 0; }
void layer_setMasks(void* l, SEL, uint32_t m) { if (View* v = static_cast<Layer*>(l)->owner) v->clips = B(m); }
void layer_noop(void*, SEL, void*) {}
}  // extern "C"

// --------------------------------------------------------------------- UILabel --

extern "C" {
void* label_text(void* s, SEL) { return static_cast<Label*>(s)->text; }
void label_setText(void* s, SEL, void* t) { setObj(&static_cast<Label*>(s)->text, t); }
void* label_font(void* s, SEL) { return static_cast<Label*>(s)->font; }
void label_setFont(void* s, SEL, void* f) { setObj(&static_cast<Label*>(s)->font, f); }
void* label_color(void* s, SEL) { return static_cast<Label*>(s)->color; }
void label_setColor(void* s, SEL, void* c) { setObj(&static_cast<Label*>(s)->color, c); }
long label_align(void* s, SEL) { return static_cast<Label*>(s)->align; }
void label_setAlign(void* s, SEL, long a) { static_cast<Label*>(s)->align = a; }
long label_lines(void* s, SEL) { return static_cast<Label*>(s)->lines; }
void label_setLines(void* s, SEL, long n) { static_cast<Label*>(s)->lines = n; }
Size label_sizeThatFits(void* s, SEL, Size z) { return labelFit(static_cast<Label*>(s), z.w); }
void label_sizeToFit(void* s, SEL) {
    Label* l = static_cast<Label*>(s);
    Size z = labelFit(l, l->lines == 1 ? 0 : l->frame.w);
    setFrameInternal(l, {l->frame.x, l->frame.y, z.w, z.h});
}
}

// -------------------------------------------------------------------- UIControl --

constexpr uint64_t kTouchDown = 1, kTouchUpInside = 64, kTouchUpOutside = 128, kValueChanged = 4096;

void sendActions(Control* c, uint64_t ev) {
    // copy: a handler may add or remove targets
    std::vector<Target> list(c->targets, c->targets + c->nt);
    for (const Target& t : list) {
        if (!(t.mask & ev)) continue;
        if (t.target && t.action) {
            if (t.action[strlen(t.action) - 1] == ':' ) send(t.target, t.action, c);
            else send(t.target, t.action);
        }
    }
}

bool insideSlop(View* v, Touch* t) {
    Point a = absOrigin(v);
    const double m = 70;
    return t->x >= a.x - m && t->y >= a.y - m && t->x < a.x + v->frame.w + m && t->y < a.y + v->frame.h + m;
}

extern "C" {
void ctl_addTarget(void* s, SEL, void* target, SEL action, unsigned long mask) {
    Control* c = static_cast<Control*>(s);
    if (c->nt + 1 > c->capt) {
        c->capt = c->capt ? c->capt * 2 : 4;
        c->targets = static_cast<Target*>(std::realloc(c->targets, static_cast<size_t>(c->capt) * sizeof(Target)));
    }
    c->targets[c->nt++] = {target, action, mask};
}
void ctl_removeTarget(void* s, SEL, void* target, SEL action, unsigned long mask) {
    Control* c = static_cast<Control*>(s);
    int64_t w = 0;
    for (int64_t i = 0; i < c->nt; ++i) {
        Target t = c->targets[i];
        if ((!target || t.target == target) && (!action || t.action == action)) t.mask &= ~mask;
        if (t.mask) c->targets[w++] = t;
    }
    c->nt = w;
}
void ctl_sendActions(void* s, SEL, unsigned long ev) { sendActions(static_cast<Control*>(s), ev); }
int ctl_isEnabled(void* s, SEL) { return static_cast<Control*>(s)->enabled; }
void ctl_setEnabled(void* s, SEL, uint32_t e) { static_cast<Control*>(s)->enabled = B(e); }
int ctl_isHighlighted(void* s, SEL) { return static_cast<Control*>(s)->highlighted; }
void ctl_setHighlighted(void* s, SEL, uint32_t e) { static_cast<Control*>(s)->highlighted = B(e); }
int ctl_isSelected(void* s, SEL) { return static_cast<Control*>(s)->selected; }
void ctl_setSelected(void* s, SEL, uint32_t e) { static_cast<Control*>(s)->selected = B(e); }
unsigned long ctl_state(void* s, SEL) {
    Control* c = static_cast<Control*>(s);
    return (c->highlighted ? 1 : 0) | (c->enabled ? 0 : 2) | (c->selected ? 4 : 0);
}
void ctl_touchesBegan(void* s, SEL, void*, void*) {
    Control* c = static_cast<Control*>(s);
    if (!c->enabled) return;
    c->highlighted = 1;
    sendActions(c, kTouchDown);
}
void ctl_touchesMoved(void* s, SEL, void* touches, void*) {
    Control* c = static_cast<Control*>(s);
    Touch* t = static_cast<Touch*>(send<void*>(touches, "anyObject"));
    if (c->enabled && t) c->highlighted = insideSlop(c, t);
}
void ctl_touchesEnded(void* s, SEL, void* touches, void*) {
    Control* c = static_cast<Control*>(s);
    Touch* t = static_cast<Touch*>(send<void*>(touches, "anyObject"));
    const bool was = c->highlighted;
    c->highlighted = 0;
    if (!c->enabled) return;
    retainObj(c);
    sendActions(c, was && (!t || insideSlop(c, t)) ? kTouchUpInside : kTouchUpOutside);
    releaseObj(c);
}
void ctl_touchesCancelled(void* s, SEL, void*, void*) { static_cast<Control*>(s)->highlighted = 0; }

// -------------------------------------------------------------------- UIButton --
void* btn_withType(void* cls, SEL, long type) {
    void* b = send<void*>(send<void*>(cls, "alloc"), "init");
    Button* bt = static_cast<Button*>(b);
    bt->type = type;
    if (type == 0) setObj(&bt->colors[0], newColor(gColor, 1, 1, 1, 1));
    return autoreleaseObj(b);
}
int stateSlot(unsigned long st) { return st == 0 ? 0 : st == 1 ? 1 : -1; }
void btn_setTitle(void* s, SEL, void* t, unsigned long st) {
    Button* b = static_cast<Button*>(s);
    const int i = stateSlot(st);
    if (i >= 0) setObj(&b->titles[i], t);
    markLayout(b);
}
void* btn_titleFor(void* s, SEL, unsigned long st) {
    Button* b = static_cast<Button*>(s);
    const int i = stateSlot(st);
    return i >= 0 ? b->titles[i] : nullptr;
}
void* btn_currentTitle(void* s, SEL) { Button* b = static_cast<Button*>(s); return b->titles[0]; }
void btn_setColor(void* s, SEL, void* c, unsigned long st) {
    Button* b = static_cast<Button*>(s);
    const int i = stateSlot(st);
    if (i >= 0) setObj(&b->colors[i], c);
}
void* btn_colorFor(void* s, SEL, unsigned long st) {
    Button* b = static_cast<Button*>(s);
    const int i = stateSlot(st);
    return i >= 0 ? b->colors[i] : nullptr;
}
void* btn_titleLabel(void* s, SEL) { return static_cast<Button*>(s)->label; }
long btn_type(void* s, SEL) { return static_cast<Button*>(s)->type; }
Size btn_sizeThatFits(void* s, SEL, Size) {
    Button* b = static_cast<Button*>(s);
    Label* l = static_cast<Label*>(b->label);
    setObj(&l->text, b->titles[0]);
    Size z = labelFit(l, 0);
    return {z.w + 16, std::max(30.0, z.h + 12)};
}
void btn_sizeToFit(void* s, SEL) {
    Button* b = static_cast<Button*>(s);
    Size z = btn_sizeThatFits(s, nullptr, {0, 0});
    setFrameInternal(b, {b->frame.x, b->frame.y, z.w, z.h});
}
}  // extern "C"

// -------------------------------------------------------------- UIScreen / device --

extern "C" {
void* scr_main(void* cls, SEL) {
    static void* s = nullptr;
    if (!s) s = allocInstance(static_cast<Class>(cls));
    return s;
}
Rect scr_bounds(void*, SEL) { return {0, 0, H().widthPt, H().heightPt}; }
double scr_scale(void*, SEL) { return H().scale; }
void* dev_current(void* cls, SEL) {
    static void* d = nullptr;
    if (!d) d = allocInstance(static_cast<Class>(cls));
    return d;
}
void* dev_systemVersion(void*, SEL) { return nsStringMake("12.0"); }
void* dev_name(void*, SEL) { return nsStringMake("iPhone"); }
long dev_idiom(void*, SEL) { return 0; }
}

// ------------------------------------------------------- storyboards / nibs --

std::map<void*, void*> gPendingViews;
struct SegueInfo { std::string dest, cls; };
std::map<void*, std::map<std::string, SegueInfo>> gSegues;  // view controller -> segues by identifier
std::map<void*, std::string> gVcStoryboard;                  // view controller -> storyboard name
std::map<void*, std::string> gVcNibNames;  // view controller -> name of the nib holding its view  // view controller -> view built from a nib (used by loadView)

struct NibBuild {
    nib::Archive ar;
    std::vector<void*> inst;
    std::vector<char> done;
    std::string name;
    int depth = 0;
    int views = 0, failedClasses = 0;
    std::map<std::string, int> unknown;
};

bool nibNumbers(const std::string& d, size_t count, double* out) {
    if (d.size() < 1) return false;
    const size_t n = d.size() - 1;
    if (n == count * 8) {
        for (size_t i = 0; i < count; ++i) std::memcpy(&out[i], d.data() + 1 + i * 8, 8);
        return true;
    }
    if (n == count * 4) {
        for (size_t i = 0; i < count; ++i) {
            float f;
            std::memcpy(&f, d.data() + 1 + i * 4, 4);
            out[i] = f;
        }
        return true;
    }
    return false;
}

double nibNumber(const nib::Value& v) { return v.type == 6 || v.type == 7 ? v.d : static_cast<double>(v.i); }

std::vector<uint32_t> nibList(const NibBuild& b, const nib::Value* v) {
    std::vector<uint32_t> out;
    if (!v || v->type != 10 || v->ref >= b.ar.objects.size()) return out;
    for (const auto& e : b.ar.objects[v->ref].values)
        if (e.type == 10) out.push_back(e.ref);
    return out;
}

const nib::Value* nibFindDeep(const NibBuild& b, const nib::Object& o, const char* key, int depth = 0) {
    if (const nib::Value* v = o.find(key)) return v;
    if (depth > 4) return nullptr;
    for (const auto& e : o.values)
        if (e.type == 10 && e.ref < b.ar.objects.size()) {
            if (const nib::Value* v = nibFindDeep(b, b.ar.objects[e.ref], key, depth + 1)) return v;
        }
    return nullptr;
}

void* nibColor(const nib::Object& o) {
    double r = 0, g = 0, bl = 0, a = 1;
    if (const auto* v = o.find("NSRGB")) {
        std::string t = v->data;
        t.push_back(0);
        std::sscanf(t.c_str(), "%lf %lf %lf", &r, &g, &bl);
    } else if (const auto* w = o.find("NSWhite")) {
        std::string t = w->data;
        t.push_back(0);
        std::sscanf(t.c_str(), "%lf", &r);
        g = bl = r;
    } else if (o.find("UIRed") || o.find("UIGreen") || o.find("UIBlue")) {
        if (auto* v = o.find("UIRed")) r = nibNumber(*v);
        if (auto* v = o.find("UIGreen")) g = nibNumber(*v);
        if (auto* v = o.find("UIBlue")) bl = nibNumber(*v);
    } else if (const auto* w = o.find("UIWhite")) {
        r = g = bl = nibNumber(*w);
    } else {
        return nullptr;
    }
    if (auto* v = o.find("UIAlpha")) a = nibNumber(*v);
    return send<void*>(gColor, "colorWithRed:green:blue:alpha:", r, g, bl, a);
}

void* nibColorRef(const NibBuild& b, const nib::Value* v) {
    if (!v || v->type != 10 || v->ref >= b.ar.objects.size()) return nullptr;
    return nibColor(b.ar.objects[v->ref]);
}

std::string nibStr(const NibBuild& b, const nib::Value* v) {
    if (!v) return {};
    std::string s;
    if (v->type == 8) {
        s = v->data;
    } else if (v->type == 10 && v->ref < b.ar.objects.size()) {
        const nib::Object& o = b.ar.objects[v->ref];
        if (const auto* x = o.find("NS.bytes")) s = x->data;
        else if (const auto* y = o.find("NS.string")) s = y->data;
    }
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
}

void* nibString(const NibBuild& b, const nib::Value* v) {
    if (!v || (v->type != 8 && v->type != 10)) return nullptr;
    const std::string s = nibStr(b, v);
    return s.empty() ? nullptr : nsStringMake(s);
}

void nibApplyView(NibBuild& b, void* obj, const nib::Object& o) {
    double r[4];
    bool framed = false;
    if (const auto* bounds = o.find("UIBounds")) {
        double c[2] = {0, 0};
        if (nibNumbers(bounds->data, 4, r)) {
            if (const auto* ctr = o.find("UICenter")) nibNumbers(ctr->data, 2, c);
            else { c[0] = r[0] + r[2] / 2; c[1] = r[1] + r[3] / 2; }
            send(obj, "setFrame:", Rect{c[0] - r[2] / 2, c[1] - r[3] / 2, r[2], r[3]});
            framed = true;
        }
    }
    if (!framed)
        if (const auto* fr = o.find("UIFrame"))
            if (nibNumbers(fr->data, 4, r)) send(obj, "setFrame:", Rect{r[0], r[1], r[2], r[3]});
    if (void* c = nibColorRef(b, o.find("UIBackgroundColor"))) send(obj, "setBackgroundColor:", c);
    if (const auto* v = o.find("UIAlpha")) send(obj, "setAlpha:", nibNumber(*v));
    if (const auto* v = o.find("UIHidden")) send(obj, "setHidden:", static_cast<uint32_t>(v->i != 0));
    if (const auto* v = o.find("UITag")) send(obj, "setTag:", static_cast<int64_t>(v->i));
    if (const auto* v = o.find("UIClipsToBounds")) send(obj, "setClipsToBounds:", static_cast<uint32_t>(v->i != 0));
    if (isKindOf(obj, gLabel)) {
        if (void* t = nibString(b, o.find("UIText"))) send(obj, "setText:", t);
        if (void* c = nibColorRef(b, o.find("UITextColor"))) send(obj, "setTextColor:", c);
        if (const auto* fv = o.find("UIFont"))
            if (fv->type == 10 && fv->ref < b.ar.objects.size())
                if (const auto* sz = nibFindDeep(b, b.ar.objects[fv->ref], "UIFontPointSize"))
                    send(obj, "setFont:", send<void*>(gFont, "systemFontOfSize:", nibNumber(*sz)));
        if (const auto* v = o.find("UITextAlignment")) send(obj, "setTextAlignment:", static_cast<int64_t>(v->i));
    }
    if (isKindOf(obj, gButton)) {
        if (const auto* t = nibFindDeep(b, o, "UITitle"))
            if (void* s = nibString(b, t)) send(obj, "setTitle:forState:", s, static_cast<uint64_t>(0));
        if (const auto* sc = nibFindDeep(b, o, "UITitleColor"))
            if (void* c = nibColorRef(b, sc)) send(obj, "setTitleColor:forState:", c, static_cast<uint64_t>(0));
    }
    if (isKindOf(obj, gScrollV))
        if (const auto* cs = o.find("UIContentSize")) {
            double s[2];
            if (nibNumbers(cs->data, 2, s)) send(obj, "setContentSize:", Size{s[0], s[1]});
        }
}

bool nibSkipClass(const std::string& cn) { return cn == "UIProxyObject" || cn.find("SegueTemplate") != std::string::npos || cn.empty() || cn.compare(0, 2, "NS") == 0; }

void* nibBuild(NibBuild& b, uint32_t idx) {
    if (idx >= b.ar.objects.size() || b.depth > 40) return nullptr;
    if (b.done[idx]) return b.inst[idx];
    b.done[idx] = 1;
    const nib::Object& o = b.ar.objects[idx];
    std::string cn = o.cls;
    if (cn == "UIColor") return b.inst[idx] = nibColor(o);
    if (cn == "UIClassSwapper") {  // a view or controller of a custom class: the real class is named inside
        std::string real = nibStr(b, o.find("UIClassName"));
        if (real.empty() || !lookUpClass(real)) real = nibStr(b, o.find("UIOriginalClassName"));
        cn = real;
    }
    if (nibSkipClass(cn)) return nullptr;
    Class cls = lookUpClass(cn);
    if (!cls) {
        b.unknown[cn]++;
        b.failedClasses++;
        return nullptr;
    }
    b.depth++;
    // Nibs build objects with initWithCoder: (never init); native classes just get their defaults.
    void* obj = send<void*>(cls, "alloc");
    if (isKindOf(obj, gView)) applyDefaults(V(obj));
    if (lookupMethod(cls, S("initWithCoder:"))) {
        if (void* r = send<void*>(obj, "initWithCoder:", static_cast<void*>(nullptr))) obj = r;
    } else if (!isKindOf(obj, gView) && !isKindOf(obj, gVC)) {
        obj = send<void*>(obj, "init");
    }
    autoreleaseObj(obj);
    b.inst[idx] = obj;
    if (gBarItem && isKindOf(obj, gBarItem)) {
        if (void* t = nibString(b, o.find("UITitle"))) send(obj, "setTitle:", t);
        if (const auto* cv = o.find("UICustomView"))
            if (cv->type == 10)
                if (void* v = nibBuild(b, cv->ref)) send(obj, "setCustomView:", v);
    } else if (gNavItem && isKindOf(obj, gNavItem)) {
        if (void* t = nibString(b, o.find("UITitle"))) send(obj, "setTitle:", t);
        if (const auto* l = o.find("UILeftBarButtonItem"))
            if (l->type == 10)
                if (void* it = nibBuild(b, l->ref)) send(obj, "setLeftBarButtonItem:", it);
        if (const auto* r = o.find("UIRightBarButtonItem"))
            if (r->type == 10)
                if (void* it = nibBuild(b, r->ref)) send(obj, "setRightBarButtonItem:", it);
    } else if (isKindOf(obj, gView)) {
        b.views++;
        nibApplyView(b, obj, o);
        for (uint32_t sub : nibList(b, o.find("UISubviews"))) {
            void* sv = nibBuild(b, sub);
            if (sv && isKindOf(sv, gView)) send(obj, "addSubview:", sv);
        }
    } else if (isKindOf(obj, gVC)) {
        if (const auto* v = o.find("UIView"))
            if (v->type == 10)
                if (void* view = nibBuild(b, v->ref))
                    if (isKindOf(view, gView)) gPendingViews[obj] = retainObj(view);
        const std::string nn = nibStr(b, o.find("UINibName"));
        if (!nn.empty()) gVcNibNames[obj] = nn;
        if (const auto* ni = o.find("UINavigationItem"))
            if (ni->type == 10)
                if (void* item = nibBuild(b, ni->ref))
                    if (gNavItem && isKindOf(item, gNavItem)) setObj(&static_cast<VC*>(obj)->navItem, item);
        if (const auto* t = nibFindDeep(b, o, "UITitle"))
            if (void* s = nibString(b, t)) send(obj, "setTitle:", s);
    }
    b.depth--;
    return obj;
}

void nibSetProperty(void* obj, const std::string& prop, void* value) {
    if (!obj || prop.empty()) return;
    std::string setter = "set";
    setter += static_cast<char>(std::toupper(static_cast<unsigned char>(prop[0])));
    setter += prop.substr(1) + ":";
    if (responds(obj, setter.c_str())) {
        send(obj, setter.c_str(), value);
        return;
    }
    if (setIvarByName(obj, "_" + prop, value) || setIvarByName(obj, prop, value)) return;
    nib::log("  outlet '" + prop + "' on " + classNameOf(*static_cast<Class*>(obj)) + " could not be set");
}

// Wires outlets and actions of a nib; `owner` stands in for File's Owner.
void nibConnect(NibBuild& b, void* owner) {
    if (b.ar.objects.empty()) return;
    const auto* conns = b.ar.objects[0].find("UINibConnectionsKey");
    int outlets = 0, actions = 0;
    for (uint32_t c : nibList(b, conns)) {
        const nib::Object& co = b.ar.objects[c];
        const auto* src = co.find("UISource");
        const auto* dst = co.find("UIDestination");
        if (!src || !dst || src->type != 10 || dst->type != 10) continue;
        auto resolve = [&](uint32_t i) -> void* {
            if (i < b.ar.objects.size() && b.ar.objects[i].cls == "UIProxyObject") {
                const std::string id = nibStr(b, b.ar.objects[i].find("UIProxiedObjectIdentifier"));
                return id == "IBFilesOwner" ? owner : nullptr;  // other proxies stand for objects of other nibs
            }
            return nibBuild(b, i);
        };
        void* s = resolve(src->ref);
        void* d = resolve(dst->ref);
        const std::string label = nibStr(b, co.find("UILabel"));
        if (co.cls == "UIRuntimeOutletConnection") {
            // The controller's own view is delivered by loadView (gPendingViews), so a custom loadView can replace it.
            if (label == "view" && s == owner && owner && isKindOf(owner, gVC)) continue;
            if (s && d) {
                nibSetProperty(s, label, d);
                ++outlets;
            }
        } else if (co.cls == "UIRuntimeEventConnection") {
            if (s && d && responds(s, "addTarget:action:forControlEvents:")) {
                const auto* mask = co.find("UIEventMask");
                send(s, "addTarget:action:forControlEvents:", d, S(label.c_str()), static_cast<uint64_t>(mask ? mask->i : 64));
                ++actions;
            }
        }
    }
    nib::log("  connections: " + std::to_string(outlets) + " outlets, " + std::to_string(actions) + " actions");
    for (void* o : b.inst)
        if (o && responds(o, "awakeFromNib")) send(o, "awakeFromNib");
}

void nibDump(const nib::Archive& ar, const std::string& name) {
    nib::log("  [" + name + "] " + std::to_string(ar.objects.size()) + " objects");
    for (size_t i = 0; i < ar.objects.size() && i < 90; ++i) {
        std::string l = "    #" + std::to_string(i) + " " + ar.objects[i].cls + ":";
        for (const auto& v : ar.objects[i].values) {
            l += " " + v.key;
            if (v.type == 10) l += "->" + std::to_string(v.ref);
            else if (v.type == 8) l += "(data" + std::to_string(v.data.size()) + ")";
        }
        if (l.size() > 400) l.resize(400);
        nib::log(l);
    }
}

bool nibLoadArchive(const std::string& path, nib::Archive& ar) {
    const auto* f = nib::bundleFile(path);
    if (!f) return false;
    std::string err;
    if (!nib::parse(f->data(), f->size(), ar, &err)) {
        nib::log("  cannot parse " + path + ": " + err);
        return false;
    }
    return true;
}

void* nibLoadController(const std::string& sb, const std::string& ident, const analysis::Plist* map, int depth);

bool nibIsControllerClass(const std::string& cn) {
    if (nibSkipClass(cn)) return false;
    for (Class k = lookUpClass(cn); k; k = k->superclass)
        if (k == gVC) return true;
    return false;
}

std::string nibSwapperClass(const NibBuild& b, const nib::Object& ob) {
    if (ob.cls != "UIClassSwapper") return ob.cls;
    std::string cn = nibStr(b, ob.find("UIClassName"));
    if (cn.empty() || !lookUpClass(cn)) cn = nibStr(b, ob.find("UIOriginalClassName"));
    return cn;
}

void nibRegisterSegues(NibBuild& b, uint32_t idx, void* vc, const std::string& sb) {
    gVcStoryboard[vc] = sb.size() > 12 ? sb.substr(0, sb.size() - 12) : sb;
    for (uint32_t t : nibList(b, b.ar.objects[idx].find("UIStoryboardSegueTemplates"))) {
        const nib::Object& to = b.ar.objects[t];
        const std::string sid = nibStr(b, to.find("UIIdentifier"));
        const std::string dest = nibStr(b, to.find("UIDestinationViewControllerIdentifier"));
        if (!dest.empty()) gSegues[vc][sid] = SegueInfo{dest, nibStr(b, to.find("UISegueClassName"))};
    }
    if (auto it = gSegues.find(vc); it != gSegues.end()) {
        std::string l = "  segues of " + classNameOf(*static_cast<Class*>(vc)) + ":";
        for (const auto& kv : it->second) l += " '" + kv.first + "'->" + kv.second.dest;
        nib::log(l);
    }
}

// Loads the nib holding a controller's view (named by UINibName, or <nib>-view-*) and wires it to `vc`.
void nibAttachView(const std::string& sb, const std::string& nibName, void* vc) {
    if (gPendingViews.count(vc)) return;
    std::vector<std::string> candidates;
    if (auto it = gVcNibNames.find(vc); it != gVcNibNames.end()) {
        candidates.push_back(sb + "/" + it->second + ".nib");
        candidates.push_back(sb + "/" + it->second);
    }
    for (const auto& path : nib::bundleList(sb + "/" + nibName + "-view-")) candidates.push_back(path);
    for (const auto& path : candidates) {
        NibBuild vb;
        if (!nibLoadArchive(path, vb.ar)) continue;
        nibDump(vb.ar, path.substr(sb.size() + 1));
        vb.inst.assign(vb.ar.objects.size(), nullptr);
        vb.done.assign(vb.ar.objects.size(), 0);
        std::vector<uint32_t> order = nibList(vb, vb.ar.objects.empty() ? nullptr : vb.ar.objects[0].find("UINibTopLevelObjectsKey"));
        for (uint32_t i = 0; i < vb.ar.objects.size(); ++i) order.push_back(i);
        for (uint32_t i : order) {
            if (i >= vb.ar.objects.size() || nibSkipClass(vb.ar.objects[i].cls == "UIClassSwapper" ? "x" : vb.ar.objects[i].cls)) continue;
            void* v = nibBuild(vb, i);
            if (v && isKindOf(v, gView)) {
                gPendingViews[vc] = retainObj(v);
                nibConnect(vb, vc);
                nib::log("  view from " + path.substr(sb.size() + 1) + ": " + std::to_string(vb.views) + " views");
                for (const auto& kv : vb.unknown) nib::log("  unknown class in nib: " + kv.first);
                return;
            }
        }
    }
    nib::log("  no view found for " + classNameOf(*static_cast<Class*>(vc)));
}

void* nibLoadControllerNib(const std::string& sb, const std::string& nibName, const std::string& ident, const analysis::Plist* map, int depth) {
    NibBuild b;
    b.name = nibName;
    if (!nibLoadArchive(sb + "/" + nibName + ".nib", b.ar)) {
        nib::log("  missing nib " + sb + "/" + nibName + ".nib");
        return nullptr;
    }
    nibDump(b.ar, nibName);
    b.inst.assign(b.ar.objects.size(), nullptr);
    b.done.assign(b.ar.objects.size(), 0);
    void* vc = nullptr;
    uint32_t vcIndex = 0;
    for (uint32_t i = 0; i < b.ar.objects.size() && !vc; ++i)
        if (nibIsControllerClass(nibSwapperClass(b, b.ar.objects[i]))) {
            vc = nibBuild(b, i);
            vcIndex = i;
        }
    if (!vc) {
        nib::log("  no view controller found in " + nibName);
        return nullptr;
    }
    nib::log("  controller: " + classNameOf(*static_cast<Class*>(vc)));
    nibRegisterSegues(b, vcIndex, vc, sb);
    nibAttachView(sb, nibName, vc);
    // Navigation controllers carry their root controller inside their own nib (a class swapper), or name it by identifier.
    std::vector<void*> children;
    if (isKindOf(vc, gNavVC)) {
        for (const char* key : {"UIViewControllers", "UIChildViewControllers"}) {
            if (!children.empty()) break;
            for (uint32_t el : nibList(b, b.ar.objects[vcIndex].find(key))) {
                if (el >= b.ar.objects.size() || b.ar.objects[el].cls != "UIClassSwapper") continue;
                if (!nibIsControllerClass(nibSwapperClass(b, b.ar.objects[el]))) continue;
                if (void* child = nibBuild(b, el)) {
                    nibRegisterSegues(b, el, child, sb);
                    nibAttachView(sb, nibName, child);
                    children.push_back(child);
                }
            }
        }
    }
    nibConnect(b, vc);
    if (!children.empty()) {
        send(vc, "setViewControllers:animated:", nsArrayMake(children), 0u);
        nib::log("  navigation root: " + classNameOf(*static_cast<Class*>(children[0])) + " (inside the navigation nib)");
    } else if (map && depth < 6 && isKindOf(vc, gNavVC)) {
        for (const char* key : {"UIViewControllers", "UIChildViewControllers"})
            for (uint32_t el : nibList(b, b.ar.objects[vcIndex].find(key))) {
                if (el >= b.ar.objects.size() || b.ar.objects[el].cls != "UIProxyObject") continue;
                const std::string s = nibStr(b, b.ar.objects[el].find("UIProxiedObjectIdentifier"));
                if (s.empty() || s == ident || !map->get(s)) continue;
                if (void* child = nibLoadController(sb, s, map, depth + 1)) {
                    send(vc, "setViewControllers:animated:", nsArrayMake({child}), 0u);
                    nib::log("  navigation root (by identifier): " + s);
                    return vc;
                }
            }
    }
    nib::log("  built " + std::to_string(b.views) + " views, " + std::to_string(b.failedClasses) + " objects of unknown classes");
    for (const auto& kv : b.unknown) nib::log("  unknown class in nib: " + kv.first);
    return vc;
}

void* nibLoadController(const std::string& sb, const std::string& ident, const analysis::Plist* map, int depth) {
    std::string nibName = ident;
    if (map)
        if (const auto* v = map->get(ident))
            if (v->type == analysis::Plist::Type::String) nibName = v->text;
    return nibLoadControllerNib(sb, nibName, ident, map, depth);
}

struct StoryboardInfo {
    analysis::Plist info;
    std::string dir, entry;
    bool ok = false;
};

StoryboardInfo nibOpenStoryboard(const std::string& name) {
    StoryboardInfo si;
    si.dir = name + ".storyboardc";
    const auto* f = nib::bundleFile(si.dir + "/Info.plist");
    if (!f) {
        nib::log("storyboard '" + name + "' is not in the bundle");
        return si;
    }
    std::string err;
    if (!analysis::parsePlist(f->data(), f->size(), si.info, &err)) {
        nib::log("cannot read " + si.dir + "/Info.plist: " + err);
        return si;
    }
    si.entry = si.info.stringOr("UIStoryboardDesignatedEntryPointIdentifier");
    si.ok = true;
    std::string keys;
    for (const auto& k : si.info.keys) keys += " " + k;
    nib::log("storyboard " + si.dir + ": keys:" + keys + "; entry '" + si.entry + "'");
    return si;
}

void* nibStoryboardController(const std::string& name, const std::string& ident /* empty = initial */) {
    StoryboardInfo si = nibOpenStoryboard(name);
    if (!si.ok) return nullptr;
    const std::string id = ident.empty() ? si.entry : ident;
    if (id.empty()) return nullptr;
    return nibLoadController(si.dir, id, si.info.get("UIViewControllerIdentifiersToNibNames"), 0);
}

std::string mainStoryboardName() {
    const auto* f = nib::bundleFile("Info.plist");
    if (!f) return {};
    analysis::Plist p;
    std::string err;
    if (!analysis::parsePlist(f->data(), f->size(), p, &err)) return {};
    std::string n = p.stringOr("UIMainStoryboardFile~iphone");
    if (n.empty()) n = p.stringOr("UIMainStoryboardFile");
    return n;
}

// ------------------------------------------------------------ UIViewController --

extern "C" {
void* vc_init(void* s, SEL) { return s; }
void* nso_initCoder(void* s, SEL, void*) { return s; }
void* vc_initNib(void* s, SEL, void*, void*) { return s; }
void vc_loadView(void* s, SEL) {
    if (auto it = gPendingViews.find(s); it != gPendingViews.end()) {
        setObj(&static_cast<VC*>(s)->view, it->second);
        releaseObj(it->second);
        gPendingViews.erase(it);
        return;
    }
    View* v = static_cast<View*>(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, 0, H().widthPt, H().heightPt}));
    setObj(&static_cast<VC*>(s)->view, v);
    releaseObj(v);
}
void* vc_view(void* s, SEL) {
    VC* vc = static_cast<VC*>(s);
    if (!vc->view) {
        send(s, "loadView");
        if (!vc->view) loader::guestFatal("UIViewController loadView did not set a view");
        vc->loaded = 1;
        send(s, "viewDidLoad");
    }
    return vc->view;
}
int vc_isViewLoaded(void* s, SEL) { return static_cast<VC*>(s)->view != nullptr; }
void vc_setView(void* s, SEL, void* v) { setObj(&static_cast<VC*>(s)->view, v); }
void* vc_title(void* s, SEL) { return static_cast<VC*>(s)->title; }
void vc_setTitle(void* s, SEL, void* t) { setObj(&static_cast<VC*>(s)->title, t); }
void vc_dealloc(void* s, SEL) {
    VC* vc = static_cast<VC*>(s);
    setObj(&vc->view, nullptr);
    setObj(&vc->title, nullptr);
    setObj(&vc->navItem, nullptr);
    nsobjectDealloc(s);
}
void vc_noopBool(void*, SEL, uint32_t) {}

// ------------------------------------------------------------------- UIWindow --
void* win_init(void* s, SEL, Rect f) { applyDefaults(V(s)); V(s)->frame = f; V(s)->hidden = 1; return s; }
void* win_initScreen(void* s, SEL) { applyDefaults(V(s)); V(s)->frame = {0, 0, H().widthPt, H().heightPt}; V(s)->hidden = 1; return s; }
void win_installRoot(Window* w) {
    if (!w->root) return;
    View* v = V(send<void*>(w->root, "view"));
    setFrameInternal(v, {0, 0, w->frame.w, w->frame.h});
    v->autoresize = 18;
    insertSub(w, v, 0);
}
void win_setRoot(void* s, SEL, void* vc) {
    Window* w = static_cast<Window*>(s);
    if (w->root) {
        View* old = V(send<void*>(w->root, "view"));
        if (old->superview == w) removeSub(old);
    }
    setObj(&w->root, vc);
    win_installRoot(w);
    if (w->visible && vc) {
        send(vc, "viewWillAppear:", 0u);
        send(vc, "viewDidAppear:", 0u);
    }
}
void* win_root(void* s, SEL) { return static_cast<Window*>(s)->root; }
void win_makeKeyAndVisible(void* s, SEL) {
    Window* w = static_cast<Window*>(s);
    w->hidden = 0;
    view_setHidden(w, nullptr, 0);
    w->key = 1;
    if (gAppObj) gAppObj->keyWindow = w;
    if (!w->visible) {
        w->visible = 1;
        if (w->root) {
            send(w->root, "viewWillAppear:", 0u);
            send(w->root, "viewDidAppear:", 0u);
        }
    }
}
int win_isKey(void* s, SEL) { return static_cast<Window*>(s)->key; }
void* win_screen(void*, SEL) { return scr_main(gScreen, nullptr); }

// ---------------------------------------------------------------- UIApplication --
void* app_shared(void*, SEL) {
    if (!gAppObj) {
        gAppObj = static_cast<App*>(send<void*>(send<void*>(gApp, "alloc"), "init"));
    }
    return gAppObj;
}
void* app_delegate(void* s, SEL) { return static_cast<App*>(s)->delegate; }
void app_setDelegate(void* s, SEL, void* d) { setObj(&static_cast<App*>(s)->delegate, d); }
void* app_keyWindow(void* s, SEL) { return static_cast<App*>(s)->keyWindow; }
void* app_windows(void*, SEL) { return nsArrayMake(std::vector<void*>(gWindows.begin(), gWindows.end())); }
long app_state(void*, SEL) { return 0; }
int app_openURL(void*, SEL, void*) { return 0; }
}  // extern "C"

// -------------------------------------------------------------------- UITouch ----

extern "C" {
Point touch_location(void* s, SEL, void* view) {
    Touch* t = static_cast<Touch*>(s);
    if (!view) return {t->x, t->y};
    Point o = absOrigin(V(view));
    return {t->x - o.x + V(view)->bx, t->y - o.y + V(view)->by};
}
void* touch_view(void* s, SEL) { return static_cast<Touch*>(s)->view; }
long touch_phase(void* s, SEL) { return static_cast<Touch*>(s)->phase; }
long touch_tapCount(void*, SEL) { return 1; }
}

// ------------------------------------------------------------------- rendering --

struct DL {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void f32(double d) { float f = static_cast<float>(d); uint32_t v; std::memcpy(&v, &f, 4); u32(v); }
};

void renderView(DL& dl, View* v, double ox, double oy, double a) {
    if (v->hidden || v->alpha < 0.01) return;
    a *= v->alpha;
    const double x = ox + v->frame.x, y = oy + v->frame.y, w = v->frame.w, h = v->frame.h;
    if (v->bg) {
        if (const uint32_t c = argbOf(v->bg, a); (c >> 24) != 0) {
            dl.u8(1); dl.f32(x); dl.f32(y); dl.f32(w); dl.f32(h); dl.f32(v->radius); dl.u32(c);
        }
    }
    if (v->borderW > 0 && v->borderColor) {
        dl.u8(2); dl.f32(x); dl.f32(y); dl.f32(w); dl.f32(h); dl.f32(v->radius); dl.f32(v->borderW); dl.u32(argbOf(v->borderColor, a));
    }
    auto text = [&](Label* l, void* str, void* color, double tx, double ty, double tw, double th, double dim) {
        const std::string s = nsStringValue(str);
        if (s.empty()) return;
        const Font* f = static_cast<Font*>(l->font);
        dl.u8(3); dl.f32(tx); dl.f32(ty); dl.f32(tw); dl.f32(th); dl.f32(f ? f->size : 17);
        dl.u32(argbOf(color, a * dim));
        dl.u8(f && f->bold); dl.u8(static_cast<uint8_t>(l->align == 1 ? 1 : l->align == 2 ? 2 : 0));
        dl.u8(static_cast<uint8_t>(std::min<int64_t>(l->lines, 255))); dl.u8(0);
        dl.u32(static_cast<uint32_t>(s.size()));
        dl.b.insert(dl.b.end(), s.begin(), s.end());
    };
    if (isKindOf(v, gButton)) {
        Button* b = static_cast<Button*>(v);
        Label* l = static_cast<Label*>(b->label);
        const bool hi = b->highlighted;
        void* title = (hi && b->titles[1]) ? b->titles[1] : b->titles[0];
        void* color = (hi && b->colors[1]) ? b->colors[1] : b->colors[0];
        text(l, title, color, x, y, w, h, (hi && !b->colors[1]) ? 0.4 : (b->enabled ? 1.0 : 0.4));
    } else if (isKindOf(v, gLabel)) {
        Label* l = static_cast<Label*>(v);
        text(l, l->text, l->color, x, y, w, h, 1.0);
    }
    const bool clip = v->clips || (v->radius > 0 && v->bg);
    if (clip) { dl.u8(4); dl.f32(x); dl.f32(y); dl.f32(w); dl.f32(h); dl.f32(v->radius); }
    for (int64_t i = 0; i < v->nsubs; ++i) renderView(dl, V(v->subs[i]), x - v->bx, y - v->by, a);
    if (clip) dl.u8(5);
}

void layoutTree(View* v, int depth = 0) {
    if (depth > 200) return;
    if (v->needsLayout) {
        v->needsLayout = 0;
        retainObj(v);
        send(v, "layoutSubviews");
        releaseObj(v);
    }
    for (int64_t i = 0; i < v->nsubs; ++i) layoutTree(V(v->subs[i]), depth + 1);
}

void publishFrame() {
    for (size_t i = 0; i < gWindows.size(); ++i) layoutTree(gWindows[i]);
    DL dl;
    dl.u32(0x4C444C49); dl.u32(1); dl.f32(H().widthPt); dl.f32(H().heightPt);
    for (View* w : gWindows) renderView(dl, w, 0, 0, 1.0);
    Host& h = H();
    {
        std::lock_guard<std::mutex> lk(h.mu);
        if (h.seq != 0 && h.frame == dl.b) return;
        h.frame = std::move(dl.b);
        ++h.seq;
    }
    h.frameCv.notify_all();
}

// ----------------------------------------------------------------- touch dispatch --

View* gTouchScroll = nullptr;
Point gBegan{0, 0}, gScrollStart{0, 0};
bool gMoved = false, gDragging = false;

void fireTaps(View* hit) {
    for (View* v = hit; v; v = v->superview) {
        std::vector<Gesture*> list;
        for (auto& e : gGestures) if (e.first == v && isKindOf(e.second, gTapGesture)) list.push_back(e.second);
        for (Gesture* g : list) {
            if (g->action && g->target) send(g->target, g->action, static_cast<void*>(g));
        }
        if (!list.empty()) return;  // the innermost view with a tap recognizer handles it
    }
}

void* ev_allTouches(void*, SEL) { return gCurTouches; }

void handleTouch(int phase, double x, double y) {
    if (!gEventObj) gEventObj = allocInstance(gEvent);
    if (phase == ui::kTouchBegan) {
        if (gTouchView) { releaseObj(gTouchView); gTouchView = nullptr; }
        for (size_t i = gWindows.size(); i-- > 0;) {
            View* w = gWindows[i];
            Point wp{x - w->frame.x, y - w->frame.y};
            if (void* hit = send<void*>(w, "hitTest:withEvent:", wp, gEventObj)) { gTouchView = retainObj(hit); break; }
        }
        gBegan = {x, y};
        gMoved = gDragging = false;
        gTouchScroll = nullptr;
        for (View* v = V(gTouchView); v; v = v->superview)
            if (isKindOf(v, gScrollV)) { gTouchScroll = v; gScrollStart = {v->bx, v->by}; break; }
    }
    if (!gTouchView) return;
    if (std::fabs(x - gBegan.x) > 10 || std::fabs(y - gBegan.y) > 10) gMoved = true;
    auto deliver = [&](const char* sel, int ph) {
        Touch* t = static_cast<Touch*>(allocInstance(gTouch));
        t->x = x; t->y = y; t->view = V(gTouchView); t->phase = ph;
        void* set = nsArrayMake({t});
        releaseObj(t);
        gCurTouches = set;
        send(gTouchView, sel, set, gEventObj);
    };
    if (phase == ui::kTouchMoved && gTouchScroll && !gDragging && gMoved) {
        gDragging = true;  // the scroll view takes over: whatever was pressed is cancelled
        deliver("touchesCancelled:withEvent:", ui::kTouchCancelled);
    }
    if (gDragging) {
        Scroll* sv = static_cast<Scroll*>(gTouchScroll);
        const double maxX = std::max(0.0, sv->cw - sv->frame.w), maxY = std::max(0.0, sv->ch - sv->frame.h);
        sv->bx = std::min(maxX, std::max(0.0, gScrollStart.x - (x - gBegan.x)));
        sv->by = std::min(maxY, std::max(0.0, gScrollStart.y - (y - gBegan.y)));
        if (phase == ui::kTouchEnded || phase == ui::kTouchCancelled) { releaseObj(gTouchView); gTouchView = nullptr; gDragging = false; }
        return;
    }
    const char* sel = phase == ui::kTouchBegan ? "touchesBegan:withEvent:" : phase == ui::kTouchMoved ? "touchesMoved:withEvent:"
                    : phase == ui::kTouchEnded ? "touchesEnded:withEvent:" : "touchesCancelled:withEvent:";
    View* hit = V(gTouchView);
    deliver(sel, phase);
    if (phase == ui::kTouchEnded || phase == ui::kTouchCancelled) {
        retainObj(hit);
        releaseObj(gTouchView);
        gTouchView = nullptr;
        if (phase == ui::kTouchEnded && !gMoved) fireTaps(hit);
        releaseObj(hit);
    }
}

// ----------------------------------------------------------- event loop / main --

int runLoop() {
    Host& h = H();
    publishFrame();
    std::unique_lock<std::mutex> lk(h.mu);
    while (!h.quit) {
        const int64_t now = nowNs();
        std::vector<Event> evs(h.events.begin(), h.events.end());
        h.events.clear();
        std::vector<Task> due;
        int64_t next = now + 3600LL * 1000000000LL;
        for (size_t i = 0; i < h.tasks.size();) {
            if (h.tasks[i].due <= now) { due.push_back(std::move(h.tasks[i])); h.tasks.erase(h.tasks.begin() + static_cast<long>(i)); }
            else { next = std::min(next, h.tasks[i].due); ++i; }
        }
        if (evs.empty() && due.empty()) {
            h.cv.wait_for(lk, std::chrono::nanoseconds(next - now));
            continue;
        }
        std::sort(due.begin(), due.end(), [](const Task& a, const Task& b) { return a.due != b.due ? a.due < b.due : a.seq < b.seq; });
        lk.unlock();
        void* pool = poolPush();
        for (const Event& e : evs) handleTouch(e.phase, e.x, e.y);
        for (Task& t : due) t.fn();
        publishFrame();
        poolPop(pool);
        lk.lock();
    }
    return h.quitCode;
}

extern "C" int ilayer_UIApplicationMain(int, char**, void* principal, void* delegateName) {
    Host& h = H();
    loader::setGuestInteractive(true);
    {
        std::lock_guard<std::mutex> lk(h.mu);
        h.running = true;
    }
    void* pool = poolPush();
    if (principal) {
        Class pc = lookUpClass(nsStringValue(principal));
        if (pc && !gAppObj) gAppObj = static_cast<App*>(send<void*>(send<void*>(pc, "alloc"), "init"));
    }
    App* app = static_cast<App*>(app_shared(nullptr, nullptr));
    if (delegateName) {
        Class dc = lookUpClass(nsStringValue(delegateName));
        if (!dc) loader::guestFatal("UIApplicationMain: unknown delegate class " + nsStringValue(delegateName));
        void* d = send<void*>(send<void*>(dc, "alloc"), "init");
        setObj(&app->delegate, d);
        releaseObj(d);
    }
    if (const std::string sbName = mainStoryboardName(); !sbName.empty()) {
        // Info.plist names a main storyboard: UIKit builds the window and the initial view controller itself.
        if (void* vc = nibStoryboardController(sbName, "")) {
            void* w = send<void*>(send<void*>(gWindow, "alloc"), "initWithFrame:", Rect{0, 0, H().widthPt, H().heightPt});
            send(w, "setRootViewController:", vc);
            if (void* d = app->delegate) {
                if (responds(d, "setWindow:")) send(d, "setWindow:", w);
                else setIvarByName(d, "_window", w);
            }
            send(w, "makeKeyAndVisible");
        } else {
            nib::log("the main storyboard '" + sbName + "' produced no view controller");
        }
    }
    if (void* d = app->delegate) {
        if (responds(d, "application:didFinishLaunchingWithOptions:")) send<int>(d, "application:didFinishLaunchingWithOptions:", app, nullptr);
        if (responds(d, "applicationDidBecomeActive:")) send(d, "applicationDidBecomeActive:", app);
    }
    poolPop(pool);
    const int code = runLoop();
    {
        std::lock_guard<std::mutex> lk(h.mu);
        h.running = false;
    }
    loader::setGuestInteractive(false);
    return code;
}

// ------------------------------------------------------- dispatch / timers (main thread) --

extern "C" {
char g_dispatchMainQ[128];
char g_dispatchOtherQ[128];
void* d_main_queue() { return g_dispatchMainQ; }
void* d_global_queue(long, unsigned long) { return g_dispatchOtherQ; }
void* d_queue_create(const char*, void*) { return g_dispatchOtherQ; }
void d_noop(void*) {}
void d_async(void*, void* blk) {
    void* b = blockRetain(blk);
    postTask(0, [b] { callBlock(b); blockRelease(b); });
}
void d_sync(void*, void* blk) { callBlock(blk); }
uint64_t d_time(uint64_t when, int64_t delta) {
    const uint64_t base = when ? when : static_cast<uint64_t>(nowNs());
    return base + static_cast<uint64_t>(delta);
}
void d_after(uint64_t when, void*, void* blk) {
    void* b = blockRetain(blk);
    const double delay = (static_cast<double>(when) - static_cast<double>(nowNs())) / 1e9;
    postTask(delay, [b] { callBlock(b); blockRelease(b); });
}
void d_once(long* pred, void* blk) {
    if (*pred) return;
    *pred = -1;
    callBlock(blk);
}
}

void fireTimer(Timer* t) {
    if (t->valid) {
        if (t->block) reinterpret_cast<void (*)(void*, void*)>(*reinterpret_cast<void**>(static_cast<char*>(t->block) + 16))(t->block, t);
        else if (t->target && t->sel) {
            if (t->sel[std::strlen(t->sel) - 1] == ':') send(t->target, t->sel, static_cast<void*>(t));
            else send(t->target, t->sel);
        }
    }
    if (t->valid && t->repeats) postTask(t->interval, [t] { fireTimer(t); });
    else { t->valid = 0; releaseObj(t); }
}
Timer* scheduleTimer(double interval, int repeats) {
    Timer* t = static_cast<Timer*>(allocInstance(gTimer));  // reference owned by the schedule
    t->interval = interval < 0.001 ? 0.001 : interval;
    t->repeats = repeats;
    t->valid = 1;
    postTask(t->interval, [t] { fireTimer(t); });
    return t;
}

extern "C" {
void* timer_scheduled(void*, SEL, double i, void* target, SEL sel, void* info, uint32_t rep) {
    Timer* t = scheduleTimer(i, B(rep));
    setObj(&t->target, target);
    t->sel = sel;
    setObj(&t->userInfo, info);
    return t;
}
void* timer_scheduledBlock(void*, SEL, double i, uint32_t rep, void* blk) {
    Timer* t = scheduleTimer(i, B(rep));
    t->block = blockRetain(blk);
    return t;
}
void timer_invalidate(void* s, SEL) { static_cast<Timer*>(s)->valid = 0; }
int timer_isValid(void* s, SEL) { return static_cast<Timer*>(s)->valid; }
void* timer_userInfo(void* s, SEL) { return static_cast<Timer*>(s)->userInfo; }
void timer_dealloc(void* s, SEL) {
    Timer* t = static_cast<Timer*>(s);
    setObj(&t->target, nullptr);
    setObj(&t->userInfo, nullptr);
    if (t->block) { blockRelease(t->block); t->block = nullptr; }
    nsobjectDealloc(s);
}
void* nso_performAfter(void* self, SEL, SEL sel, void* arg, double delay) {
    retainObj(self);
    if (arg) retainObj(arg);
    postTask(delay, [self, sel, arg] {
        if (sel[std::strlen(sel) - 1] == ':') send(self, sel, arg);
        else send(self, sel);
        if (arg) releaseObj(arg);
        releaseObj(self);
    });
    return nullptr;
}

// ---------------------------------------------------------------- Core Graphics ----
Rect cg_rectMake(double x, double y, double w, double h) { return {x, y, w, h}; }
Point cg_pointMake(double x, double y) { return {x, y}; }
Size cg_sizeMake(double w, double h) { return {w, h}; }
double cg_minX(Rect r) { return r.x; }
double cg_minY(Rect r) { return r.y; }
double cg_maxX(Rect r) { return r.x + r.w; }
double cg_maxY(Rect r) { return r.y + r.h; }
double cg_midX(Rect r) { return r.x + r.w / 2; }
double cg_midY(Rect r) { return r.y + r.h / 2; }
double cg_width(Rect r) { return r.w; }
double cg_height(Rect r) { return r.h; }
int cg_equal(Rect a, Rect b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }
int cg_contains(Rect r, Point p) { return p.x >= r.x && p.y >= r.y && p.x < r.x + r.w && p.y < r.y + r.h; }
Rect cg_inset(Rect r, double dx, double dy) { return {r.x + dx, r.y + dy, r.w - 2 * dx, r.h - 2 * dy}; }
std::string num(double v) { char b[32]; std::snprintf(b, sizeof b, "%g", v); return b; }
void* ns_fromRect(Rect r) { return nsStringMake("{{" + num(r.x) + ", " + num(r.y) + "}, {" + num(r.w) + ", " + num(r.h) + "}}"); }
void* ns_fromPoint(Point p) { return nsStringMake("{" + num(p.x) + ", " + num(p.y) + "}"); }
void* ns_fromSize(Size s) { return nsStringMake("{" + num(s.w) + ", " + num(s.h) + "}"); }
}

// ---------------------------------------------------------------------- setup ----

// ------------------------------------------------- scroll views, gestures, navigation, alerts --

void callBlock0(void* blk) { callBlock(blk); }
void callBlock1(void* blk, void* a) {
    if (blk) reinterpret_cast<void (*)(void*, void*)>(*reinterpret_cast<void**>(static_cast<char*>(blk) + 16))(blk, a);
}

extern "C" {
Size scroll_contentSize(void* s, SEL) { return {static_cast<Scroll*>(s)->cw, static_cast<Scroll*>(s)->ch}; }
void scroll_setContentSize(void* s, SEL, Size z) { static_cast<Scroll*>(s)->cw = z.w; static_cast<Scroll*>(s)->ch = z.h; }
Point scroll_offset(void* s, SEL) { return {V(s)->bx, V(s)->by}; }
void scroll_setOffset(void* s, SEL, Point p) { V(s)->bx = p.x; V(s)->by = p.y; }
void scroll_setOffsetAnimated(void* s, SEL, Point p, uint32_t) { V(s)->bx = p.x; V(s)->by = p.y; }
void* view_initWithImage(void* s, SEL, void*) { applyDefaults(V(s)); return s; }

// gestures
void* gr_init(void* s, SEL, void* target, SEL action) {
    Gesture* g = static_cast<Gesture*>(s);
    g->target = target;  // unretained, like UIKit
    g->action = action;
    g->taps = 1;
    return s;
}
void gr_setTaps(void* s, SEL, long n) { static_cast<Gesture*>(s)->taps = n; }
void* gr_view(void* s, SEL) { return static_cast<Gesture*>(s)->view; }
long gr_state(void*, SEL) { return 3; }  // UIGestureRecognizerStateEnded
void view_addGesture(void* s, SEL, void* g) {
    if (!g || !isKindOf(g, gGesture)) return;
    static_cast<Gesture*>(g)->view = V(s);
    gGestures.emplace_back(V(s), static_cast<Gesture*>(retainObj(g)));
}
void view_removeGesture(void* s, SEL, void* g) {
    for (size_t i = 0; i < gGestures.size(); ++i)
        if (gGestures[i].first == V(s) && gGestures[i].second == g) {
            gGestures.erase(gGestures.begin() + static_cast<long>(i));
            static_cast<Gesture*>(g)->view = nullptr;
            releaseObj(g);
            return;
        }
}

// view controller: containment, presentation
void* vc_nav(void* s, SEL) { return static_cast<VC*>(s)->nav; }
void* vc_presented(void* s, SEL) { return static_cast<VC*>(s)->presented; }
void* vc_presenting(void* s, SEL) { return static_cast<VC*>(s)->presenting; }
std::map<void*, void*> gParentVC;  // child -> parent (addChildViewController:)
void vc_addChild(void* s, SEL, void* child) {
    if (child) gParentVC[child] = s;
}
void vc_moveNoop(void*, SEL, void*) {}
void* vc_parent(void* s, SEL) {
    if (auto it = gParentVC.find(s); it != gParentVC.end()) return it->second;
    return static_cast<VC*>(s)->nav;
}
void* vc_children(void* s, SEL) {
    std::vector<void*> kids;
    for (const auto& kv : gParentVC)
        if (kv.second == s) kids.push_back(kv.first);
    return nsArrayMake(kids);
}

Window* topWindow() {
    if (gAppObj && gAppObj->keyWindow) return gAppObj->keyWindow;
    return gWindows.empty() ? nullptr : static_cast<Window*>(gWindows.back());
}
void vc_present(void* s, SEL, void* vc, uint32_t, void* completion) {
    VC* self = static_cast<VC*>(s);
    Window* w = topWindow();
    if (!vc || !w) return;
    setObj(&self->presented, vc);
    static_cast<VC*>(vc)->presenting = self;
    View* v = V(send<void*>(vc, "view"));
    setFrameInternal(v, {0, 0, w->frame.w, w->frame.h});
    v->autoresize = 18;
    insertSub(w, v, -1);
    send(vc, "viewWillAppear:", 0u);
    send(vc, "viewDidAppear:", 0u);
    callBlock0(completion);
}
void vc_dismiss(void* s, SEL, uint32_t, void* completion) {
    VC* self = static_cast<VC*>(s);
    VC* p = self->presented ? static_cast<VC*>(self->presented) : (self->presenting ? self : nullptr);
    if (!p) return;
    VC* owner = static_cast<VC*>(p->presenting);
    autoreleaseObj(retainObj(p));  // outlive the caller, which may be a method of p
    if (p->view) {
        send(p, "viewWillDisappear:", 0u);
        removeSub(V(p->view));
        send(p, "viewDidDisappear:", 0u);
    }
    p->presenting = nullptr;
    if (owner) setObj(&owner->presented, nullptr);
    callBlock0(completion);
}

// ---- UICollectionView / UITableView: datasource-driven cells, flow layout -------------------
struct IdxPath { Class isa; int64_t section, item; };
Class gIdx;
void* idx_collection(void* cls, SEL, long item, long section) {
    IdxPath* p = static_cast<IdxPath*>(allocInstance(static_cast<Class>(cls)));
    p->section = section; p->item = item;
    return autoreleaseObj(p);
}
long idx_item(void* s, SEL) { return static_cast<IdxPath*>(s)->item; }
long idx_section(void* s, SEL) { return static_cast<IdxPath*>(s)->section; }
struct CollInfo { void* ds = nullptr; void* delegate = nullptr; std::map<std::string, Class> reg; std::vector<void*> cells; };
std::map<void*, CollInfo>& collMap() { static std::map<void*, CollInfo> m; return m; }
void coll_setDS(void* s, SEL, void* d) { collMap()[s].ds = d; }
void coll_setDelegate(void* s, SEL, void* d) { collMap()[s].delegate = d; }
void* coll_ds(void* s, SEL) { return collMap()[s].ds; }
void* coll_delegate(void* s, SEL) { return collMap()[s].delegate; }
void coll_registerClass(void* s, SEL, void* cls, void* ident) {
    if (cls && ident) collMap()[s].reg[nsStringValue(ident)] = static_cast<Class>(cls);
}
void* coll_dequeue(void* s, SEL, void* ident, void*) {
    auto& ci = collMap()[s];
    Class c = nullptr;
    if (ident) { auto it = ci.reg.find(nsStringValue(ident)); if (it != ci.reg.end()) c = it->second; }
    if (!c) c = lookUpClass("UICollectionViewCell");
    void* cell = send<void*>(send<void*>(c, "alloc"), "initWithFrame:", Rect{0, 0, 100, 100});
    return autoreleaseObj(cell);
}
void* table_dequeue(void* s, SEL, void* ident) {
    auto& ci = collMap()[s];
    if (!ident) return nullptr;
    auto it = ci.reg.find(nsStringValue(ident));
    if (it == ci.reg.end()) return nullptr;
    return autoreleaseObj(send<void*>(send<void*>(it->second, "alloc"), "initWithFrame:", Rect{0, 0, 320, 44}));
}
void* table_dequeue2(void* s, SEL, void* ident, void*) {
    void* c = table_dequeue(s, nullptr, ident);
    if (c) return c;
    return autoreleaseObj(send<void*>(send<void*>(lookUpClass("UITableViewCell"), "alloc"), "initWithFrame:", Rect{0, 0, 320, 44}));
}
void coll_reload(void* s, SEL) {
    auto& ci = collMap()[s];
    for (void* c : ci.cells) removeSub(V(c));
    ci.cells.clear();
    void* ds = ci.ds;
    if (!ds) return;
    const bool table = isKindOf(s, lookUpClass("UITableView"));
    const double w = V(s)->frame.w;
    long sections = 1;
    if (responds(ds, table ? "numberOfSectionsInTableView:" : "numberOfSectionsInCollectionView:"))
        sections = send<long>(ds, table ? "numberOfSectionsInTableView:" : "numberOfSectionsInCollectionView:", s);
    double x = 10, y = 10, rowH = 0;
    if (table) y = 0;
    for (long sec = 0; sec < sections && sec < 16; ++sec) {
        const long n = send<long>(ds, table ? "tableView:numberOfRowsInSection:" : "collectionView:numberOfItemsInSection:", s, sec);
        for (long i = 0; i < n && i < 500; ++i) {
            void* path = idx_collection(gIdx, nullptr, i, sec);
            void* cell = send<void*>(ds, table ? "tableView:cellForRowAtIndexPath:" : "collectionView:cellForItemAtIndexPath:", s, path);
            if (!cell || !isKindOf(cell, gView)) continue;
            View* cv = V(cell);
            if (table) {
                double h = 44;
                if (ci.delegate && responds(ci.delegate, "tableView:heightForRowAtIndexPath:"))
                    h = send<double>(ci.delegate, "tableView:heightForRowAtIndexPath:", s, path);
                setFrameInternal(cv, {0, y, w, h});
                y += h;
            } else {
                Size z{cv->frame.w > 1 ? cv->frame.w : 100, cv->frame.h > 1 ? cv->frame.h : 100};
                if (ci.delegate && responds(ci.delegate, "collectionView:layout:sizeForItemAtIndexPath:"))
                    z = send<Size>(ci.delegate, "collectionView:layout:sizeForItemAtIndexPath:", s, nullptr, path);
                if (x + z.w > w - 10 && x > 10) { x = 10; y += rowH + 10; rowH = 0; }
                setFrameInternal(cv, {x, y, z.w, z.h});
                x += z.w + 10;
                rowH = std::max(rowH, z.h);
            }
            insertSub(V(s), cv, -1);
            ci.cells.push_back(cell);
        }
    }
    Scroll* sc = static_cast<Scroll*>(static_cast<View*>(s));
    sc->cw = w;
    sc->ch = table ? y : y + rowH + 10;
}
void* vc_collView(void* s, SEL) {
    VC* vc = static_cast<VC*>(s);
    void* v = vc_view(s, nullptr);
    if (v && collMap()[v].ds == nullptr) { collMap()[v].ds = s; collMap()[v].delegate = s; }
    (void)vc;
    return v;
}

// ---- UIImage (size only; nothing is drawn) and UIGraphics image contexts ----------------------
struct Img { Class isa; double w, h; };
Size gCtxSize{0, 0};
void* img_self(void* s, SEL, ...) { return s; }
Size img_size(void* s, SEL) { return {static_cast<Img*>(s)->w, static_cast<Img*>(s)->h}; }
double img_scale(void*, SEL) { return 1.0; }
void* img_nil(void*, SEL, void*) { return nullptr; }
void* img_make(Size z) {
    Img* i = static_cast<Img*>(allocInstance(lookUpClass("UIImage")));
    i->w = z.w; i->h = z.h;
    return autoreleaseObj(i);
}
extern "C" {
void ilayer_UIGraphicsBegin(double w, double h) { gCtxSize = {w, h}; }
void ilayer_UIGraphicsBeginOpts(double w, double h, int, double) { gCtxSize = {w, h}; }
void* ilayer_UIGraphicsCtx() { static int dummy; return &dummy; }
void* ilayer_UIGraphicsGetImage() { return img_make(gCtxSize); }
void ilayer_UIGraphicsEnd() {}
void* ilayer_UIImagePNG(void*) { return nullptr; }
int ilayer_syncNoop(void*) { return 0; }
}
double kAffineIdentity[6] = {1, 0, 0, 1, 0, 0};
Class gAppearance;
void* app_proxy(void*, SEL) {
    static void* p = nullptr;
    if (!p) p = allocInstance(gAppearance);
    return p;
}
void app_noop(void*, SEL) {}

// UIBarButtonItem / UINavigationItem (shown in the navigation bar)
struct BarItem { Class isa; void* title; void* custom; void* target; SEL action; int32_t enabled, pad; };
struct NavItem { Class isa; void* title; void* left; void* right; void* titleView; };
void* bi_init(void* s, SEL) { static_cast<BarItem*>(s)->enabled = 1; return s; }
void* bi_initTitle(void* s, SEL, void* title, long, void* target, SEL action) {
    BarItem* b = static_cast<BarItem*>(s);
    b->enabled = 1; setObj(&b->title, title); b->target = target; b->action = action;
    return s;
}
void* bi_initSys(void* s, SEL, long sys, void* target, SEL action) {
    static const char* names[] = {"Done", "Cancel", "Edit", "Save", "+", "Flex", "Fixed", "Compose", "Reply", "Action", "Organize", "Bookmarks", "Search", "Refresh", "Stop", "Camera", "Trash", "Play", "Pause", "Rewind", "Forward"};
    const char* n = (sys >= 0 && sys < 21) ? names[sys] : "";
    return bi_initTitle(s, nullptr, nsStringMake(n), 0, target, action);
}
void* bi_initImage(void* s, SEL, void*, long, void* target, SEL action) { return bi_initTitle(s, nullptr, nullptr, 0, target, action); }
void* bi_initCustom(void* s, SEL, void* v) {
    BarItem* b = static_cast<BarItem*>(s);
    b->enabled = 1; setObj(&b->custom, v);
    return s;
}
void* bi_title(void* s, SEL) { return static_cast<BarItem*>(s)->title; }
void bi_setTitle(void* s, SEL, void* t) { setObj(&static_cast<BarItem*>(s)->title, t); }
void* bi_custom(void* s, SEL) { return static_cast<BarItem*>(s)->custom; }
void bi_setCustom(void* s, SEL, void* v) { setObj(&static_cast<BarItem*>(s)->custom, v); }
int bi_enabled(void* s, SEL) { return static_cast<BarItem*>(s)->enabled; }
void bi_setEnabled(void* s, SEL, int e) { static_cast<BarItem*>(s)->enabled = e; }
void* bi_target(void* s, SEL) { return static_cast<BarItem*>(s)->target; }
void bi_setTarget(void* s, SEL, void* t) { static_cast<BarItem*>(s)->target = t; }
void bi_setAction(void* s, SEL, SEL a) { static_cast<BarItem*>(s)->action = a; }
void bi_noop(void*, SEL, void*) {}
void bi_dealloc(void* s, SEL) {
    BarItem* b = static_cast<BarItem*>(s);
    setObj(&b->title, nullptr); setObj(&b->custom, nullptr);
    nsobjectDealloc(s);
}
void* ni_title(void* s, SEL) { return static_cast<NavItem*>(s)->title; }
void ni_setTitle(void* s, SEL, void* t) { setObj(&static_cast<NavItem*>(s)->title, t); }
void* ni_left(void* s, SEL) { return static_cast<NavItem*>(s)->left; }
void ni_setLeft(void* s, SEL, void* v) { setObj(&static_cast<NavItem*>(s)->left, v); }
void ni_setLeftAnim(void* s, SEL, void* v, int) { setObj(&static_cast<NavItem*>(s)->left, v); }
void* ni_right(void* s, SEL) { return static_cast<NavItem*>(s)->right; }
void ni_setRight(void* s, SEL, void* v) { setObj(&static_cast<NavItem*>(s)->right, v); }
void ni_setRightAnim(void* s, SEL, void* v, int) { setObj(&static_cast<NavItem*>(s)->right, v); }
void ni_setLeftArr(void* s, SEL, void* a) {
    if (a && send<unsigned long>(a, "count")) setObj(&static_cast<NavItem*>(s)->left, send<void*>(a, "objectAtIndex:", 0ul));
}
void ni_setRightArr(void* s, SEL, void* a) {
    if (a && send<unsigned long>(a, "count")) setObj(&static_cast<NavItem*>(s)->right, send<void*>(a, "objectAtIndex:", 0ul));
}
void ni_dealloc(void* s, SEL) {
    NavItem* n = static_cast<NavItem*>(s);
    setObj(&n->title, nullptr); setObj(&n->left, nullptr); setObj(&n->right, nullptr); setObj(&n->titleView, nullptr);
    nsobjectDealloc(s);
}
void* vc_navigationItem(void* s, SEL) {
    VC* vc = static_cast<VC*>(s);
    if (!vc->navItem) {
        void* it = send<void*>(send<void*>(gNavItem, "alloc"), "init");
        setObj(&vc->navItem, it);
        releaseObj(it);
    }
    return vc->navItem;
}

void navPlaceItems(Nav* n, NavItem* ni) {
    View* bar = V(n->bar);
    for (void** c : {&n->leftCustom, &n->rightCustom})
        if (*c) { removeSub(V(*c)); *c = nullptr; }
    const double w = bar->frame.w;
    for (int side = 0; side < 2; ++side) {
        Button* btn = static_cast<Button*>(side ? n->rightBtn : n->leftBtn);
        void** custom = side ? &n->rightCustom : &n->leftCustom;
        BarItem* it = ni ? static_cast<BarItem*>(side ? ni->right : ni->left) : nullptr;
        if (side == 0 && (!it) && static_cast<VC*>(nullptr) == nullptr) {}
        if (!btn) continue;
        btn->hidden = 1;
        if (!it) continue;
        if (it->custom && isKindOf(it->custom, gView)) {
            View* cv = V(it->custom);
            const double cw = cv->frame.w > 1 ? cv->frame.w : 44, ch = cv->frame.h > 1 ? cv->frame.h : 44;
            cv->frame = {side ? w - cw - 8 : 8, 20 + (44 - ch) / 2, cw, ch};
            cv->autoresize = side ? 1 : 4;
            insertSub(bar, cv, -1);
            *custom = cv;
        } else if (it->title) {
            btn->hidden = 0;
            setObj(&btn->titles[0], it->title);
            const double tw = std::min(w * 0.4, 16.0 + 9.0 * static_cast<double>(nsStringValue(it->title).size()));
            btn->frame = {side ? w - tw - 4 : 4, 20, tw, 44};
            btn->autoresize = side ? 1 : 4;
        }
    }
}
void nav_ilayerLeft(void* s, SEL, void*) {
    Nav* n = static_cast<Nav*>(s);
    const unsigned long c = n->stack ? send<unsigned long>(n->stack, "count") : 0;
    VC* top = c ? static_cast<VC*>(send<void*>(n->stack, "objectAtIndex:", c - 1)) : nullptr;
    NavItem* ni = top ? static_cast<NavItem*>(top->navItem) : nullptr;
    BarItem* it = ni ? static_cast<BarItem*>(ni->left) : nullptr;
    if (it && it->target && it->action && it->enabled) send(it->target, it->action, it);
}
void nav_ilayerRight(void* s, SEL, void*) {
    Nav* n = static_cast<Nav*>(s);
    const unsigned long c = n->stack ? send<unsigned long>(n->stack, "count") : 0;
    VC* top = c ? static_cast<VC*>(send<void*>(n->stack, "objectAtIndex:", c - 1)) : nullptr;
    NavItem* ni = top ? static_cast<NavItem*>(top->navItem) : nullptr;
    BarItem* it = ni ? static_cast<BarItem*>(ni->right) : nullptr;
    if (it && it->target && it->action && it->enabled) send(it->target, it->action, it);
}

// UINavigationController: a 64 pt bar (status + title + back) above the top controller's view
void navRefresh(Nav* n) {
    if (!n->view) return;
    View* content = V(n->content);
    while (content->nsubs) removeSub(V(content->subs[content->nsubs - 1]));
    const int64_t count = static_cast<int64_t>(send<unsigned long>(n->stack, "count"));
    VC* top = count ? static_cast<VC*>(send<void*>(n->stack, "objectAtIndex:", static_cast<unsigned long>(count - 1))) : nullptr;
    const double barH = n->barHidden ? 0 : 64;
    View* nv = V(n->view);
    setFrameInternal(content, {0, barH, nv->frame.w, nv->frame.h - barH});
    V(n->bar)->hidden = n->barHidden;
    if (top) {
        View* v = V(send<void*>(top, "view"));
        top->nav = n;
        setFrameInternal(v, {0, 0, content->frame.w, content->frame.h});
        v->autoresize = 18;
        insertSub(content, v, -1);
        static_cast<Label*>(n->titleLabel)->text ? (void)0 : (void)0;
        NavItem* ni = static_cast<NavItem*>(top->navItem);
        setObj(&static_cast<Label*>(n->titleLabel)->text, (ni && ni->title) ? ni->title : top->title);
        navPlaceItems(n, ni);
    } else {
        navPlaceItems(n, nullptr);
    }
    V(n->backBtn)->hidden = count <= 1;
    if (count > 1) { V(n->leftBtn)->hidden = 1; if (n->leftCustom) V(n->leftCustom)->hidden = 1; }
}
void nav_loadView(void* s, SEL) {
    Nav* n = static_cast<Nav*>(s);
    const double w = H().widthPt, h = H().heightPt;
    View* root = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, 0, w, h}));
    setObj(&root->bg, newColor(gColor, 1, 1, 1, 1));
    View* content = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, 64, w, h - 64}));
    content->autoresize = 18;
    View* bar = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, 0, w, 64}));
    setObj(&bar->bg, newColor(gColor, 0.97, 0.97, 0.97, 1));
    bar->autoresize = 2;
    Label* title = static_cast<Label*>(send<void*>(send<void*>(gLabel, "alloc"), "initWithFrame:", Rect{60, 20, w - 120, 44}));
    title->align = 1;
    setObj(&title->font, newFont(17, true));
    title->autoresize = 2;
    Button* back = static_cast<Button*>(btn_withType(gButton, nullptr, 1));
    back->frame = {4, 20, 80, 44};
    setObj(&back->titles[0], nsStringMake("\u2039 Back"));
    ctl_addTarget(back, nullptr, n, S("ilayerPop:"), 64);
    Button* lb = static_cast<Button*>(btn_withType(gButton, nullptr, 1));
    Button* rb = static_cast<Button*>(btn_withType(gButton, nullptr, 1));
    lb->frame = {4, 20, 84, 44}; rb->frame = {w - 88, 20, 84, 44};
    lb->hidden = 1; rb->hidden = 1;
    ctl_addTarget(lb, nullptr, n, "ilayerLeft:", 64);
    ctl_addTarget(rb, nullptr, n, "ilayerRight:", 64);
    insertSub(bar, title, -1);
    insertSub(bar, lb, -1);
    insertSub(bar, rb, -1);
    insertSub(bar, back, -1);
    n->leftBtn = lb; n->rightBtn = rb;
    insertSub(root, content, -1);
    insertSub(root, bar, -1);
    n->content = content; n->bar = bar; n->titleLabel = title; n->backBtn = back;
    setObj(&n->view, root);
    releaseObj(root); releaseObj(content); releaseObj(bar); releaseObj(title);
    navRefresh(n);
}
void nav_ensureStack(Nav* n) { if (!n->stack) n->stack = send<void*>(send<void*>(lookUpClass("NSMutableArray"), "alloc"), "init"); }
void nav_push(void* s, SEL, void* vc, uint32_t) {
    Nav* n = static_cast<Nav*>(s);
    if (!vc) return;
    nav_ensureStack(n);
    send(n->stack, "addObject:", vc);
    static_cast<VC*>(vc)->nav = n;
    if (n->view) { navRefresh(n); send(vc, "viewWillAppear:", 0u); send(vc, "viewDidAppear:", 0u); }
}
void* nav_pop(void* s, SEL, uint32_t) {
    Nav* n = static_cast<Nav*>(s);
    nav_ensureStack(n);
    const unsigned long count = send<unsigned long>(n->stack, "count");
    if (count <= 1) return nullptr;
    void* top = send<void*>(n->stack, "objectAtIndex:", count - 1);
    retainObj(top);
    send(n->stack, "removeObjectAtIndex:", count - 1);
    static_cast<VC*>(top)->nav = nullptr;
    navRefresh(n);
    return autoreleaseObj(top);
}
void* nav_popToRoot(void* s, SEL, uint32_t a) {
    void* last = nullptr;
    while (send<unsigned long>(static_cast<Nav*>(s)->stack, "count") > 1) last = nav_pop(s, nullptr, a);
    return last;
}
void nav_ilayerPop(void* s, SEL, void*) { nav_pop(s, nullptr, 0); }
void* nav_initRoot(void* s, SEL, void* root) {
    nav_push(s, nullptr, root, 0);
    return s;
}
void* nav_viewControllers(void* s, SEL) { nav_ensureStack(static_cast<Nav*>(s)); return static_cast<Nav*>(s)->stack; }
void* nav_top(void* s, SEL) {
    Nav* n = static_cast<Nav*>(s);
    nav_ensureStack(n);
    const unsigned long c = send<unsigned long>(n->stack, "count");
    return c ? send<void*>(n->stack, "objectAtIndex:", c - 1) : nullptr;
}
void nav_setVCs(void* s, SEL, void* list, uint32_t) {
    Nav* n = static_cast<Nav*>(s);
    nav_ensureStack(n);
    send(n->stack, "removeAllObjects");
    const unsigned long c = list ? send<unsigned long>(list, "count") : 0;
    for (unsigned long i = 0; i < c; ++i) {
        void* vc = send<void*>(list, "objectAtIndex:", i);
        send(n->stack, "addObject:", vc);
        static_cast<VC*>(vc)->nav = n;
    }
    navRefresh(n);
}
void nav_setBarHidden(void* s, SEL, uint32_t h, uint32_t) { static_cast<Nav*>(s)->barHidden = B(h); navRefresh(static_cast<Nav*>(s)); }
void nav_dealloc(void* s, SEL) {
    Nav* n = static_cast<Nav*>(s);
    if (n->stack) { releaseObj(n->stack); n->stack = nullptr; }
    vc_dealloc(s, nullptr);
}

// UIAlertController / UIAlertAction
void* aa_make(void* cls, SEL, void* title, long style, void* handler) {
    AlertAction* a = static_cast<AlertAction*>(allocInstance(static_cast<Class>(cls)));
    setObj(&a->title, title);
    a->style = style;
    a->handler = handler ? blockRetain(handler) : nullptr;
    return autoreleaseObj(a);
}
void* aa_title(void* s, SEL) { return static_cast<AlertAction*>(s)->title; }
long aa_style(void* s, SEL) { return static_cast<AlertAction*>(s)->style; }
void aa_dealloc(void* s, SEL) {
    AlertAction* a = static_cast<AlertAction*>(s);
    setObj(&a->title, nullptr);
    if (a->handler) { blockRelease(a->handler); a->handler = nullptr; }
    nsobjectDealloc(s);
}
void* alert_make(void* cls, SEL, void* title, void* message, long style) {
    Alert* a = static_cast<Alert*>(send<void*>(send<void*>(cls, "alloc"), "init"));
    setObj(&a->title, title);
    setObj(&a->message, message);
    a->style = style;
    a->actions = send<void*>(send<void*>(lookUpClass("NSMutableArray"), "alloc"), "init");
    return autoreleaseObj(a);
}
void alert_addAction(void* s, SEL, void* action) { if (action) send(static_cast<Alert*>(s)->actions, "addObject:", action); }
void alert_noop(void*, SEL, void*) {}
void alert_loadView(void* s, SEL) {
    Alert* al = static_cast<Alert*>(s);
    const double W = H().widthPt, Hh = H().heightPt, bw = 270;
    View* dim = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, 0, W, Hh}));
    setObj(&dim->bg, newColor(gColor, 0, 0, 0, 0.4));
    dim->autoresize = 18;
    View* box = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{(W - bw) / 2, 0, bw, 100}));
    setObj(&box->bg, newColor(gColor, 0.97, 0.97, 0.97, 1));
    box->radius = 14;
    box->clips = 1;
    double y = 18;
    auto addText = [&](void* text, double size, bool bold) {
        if (!text || nsStringValue(text).empty()) return;
        Label* l = static_cast<Label*>(send<void*>(send<void*>(gLabel, "alloc"), "initWithFrame:", Rect{16, y, bw - 32, 20}));
        l->align = 1;
        l->lines = 0;
        setObj(&l->text, text);
        setObj(&l->font, newFont(size, bold));
        const Size z = labelFit(l, bw - 32);
        l->frame.h = z.h;
        y += z.h + 6;
        insertSub(box, l, -1);
        releaseObj(l);
    };
    addText(al->title, 17, true);
    addText(al->message, 13, false);
    y += 10;
    const unsigned long n = send<unsigned long>(al->actions, "count");
    for (unsigned long i = 0; i < n; ++i) {
        AlertAction* act = static_cast<AlertAction*>(send<void*>(al->actions, "objectAtIndex:", i));
        View* sep = V(send<void*>(send<void*>(gView, "alloc"), "initWithFrame:", Rect{0, y, bw, 0.5}));
        setObj(&sep->bg, newColor(gColor, 0.75, 0.75, 0.77, 1));
        insertSub(box, sep, -1);
        releaseObj(sep);
        Button* b = static_cast<Button*>(btn_withType(gButton, nullptr, 1));
        b->frame = {0, y + 0.5, bw, 44};
        b->tag = static_cast<int32_t>(i);
        setObj(&b->titles[0], act->title);
        if (act->style == 2) setObj(&b->colors[0], newColor(gColor, 1, 59 / 255.0, 48 / 255.0, 1));
        if (act->style == 1) setObj(&static_cast<Label*>(b->label)->font, newFont(17, true)); else setObj(&static_cast<Label*>(b->label)->font, newFont(17, false));
        ctl_addTarget(b, nullptr, al, S("ilayerAlertTap:"), 64);
        insertSub(box, b, -1);
        y += 44.5;
    }
    box->frame.h = y;
    box->frame.y = (Hh - y) / 2;
    insertSub(dim, box, -1);
    releaseObj(box);
    setObj(&al->view, dim);
    releaseObj(dim);
}
void alert_tap(void* s, SEL, void* sender) {
    Alert* al = static_cast<Alert*>(s);
    const long idx = V(sender)->tag;
    void* act = send<void*>(al->actions, "objectAtIndex:", static_cast<unsigned long>(idx));
    retainObj(act);
    vc_dismiss(s, nullptr, 0, nullptr);
    if (void* h = static_cast<AlertAction*>(act)->handler) callBlock1(h, act);
    releaseObj(act);
}
void alert_dealloc(void* s, SEL) {
    Alert* a = static_cast<Alert*>(s);
    setObj(&a->message, nullptr);
    if (a->actions) { releaseObj(a->actions); a->actions = nullptr; }
    vc_dealloc(s, nullptr);
}
}  // extern "C"

struct SegueObj { Class isa; void* ident; void* src; void* dst; };
Class gSegueCls, gStoryboardCls;
void* seg_ident(void* s, SEL) { return static_cast<SegueObj*>(s)->ident; }
void* seg_src(void* s, SEL) { return static_cast<SegueObj*>(s)->src; }
void* seg_dst(void* s, SEL) { return static_cast<SegueObj*>(s)->dst; }
void seg_dealloc(void* s, SEL) {
    SegueObj* g = static_cast<SegueObj*>(s);
    for (void* o : {g->ident, g->src, g->dst})
        if (o) releaseObj(o);
    g->ident = g->src = g->dst = nullptr;
    nsobjectDealloc(s);
}
void* seg_init(void* s, SEL, void* ident, void* src, void* dst) {
    SegueObj* g = static_cast<SegueObj*>(s);
    g->ident = ident ? retainObj(ident) : nullptr;
    g->src = src ? retainObj(src) : nullptr;
    g->dst = dst ? retainObj(dst) : nullptr;
    return s;
}
void seg_perform(void* s, SEL) {  // the default behaviour: push when there is a navigation controller, else present
    SegueObj* g = static_cast<SegueObj*>(s);
    if (!g->src || !g->dst) return;
    void* nav = send<void*>(g->src, "navigationController");
    if (nav) send(nav, "pushViewController:animated:", g->dst, 1u);
    else send(g->src, "presentViewController:animated:completion:", g->dst, 1u, nullptr);
}
void vc_performSegue(void* s, SEL, void* ident, void* sender) {
    const std::string id = ident ? nsStringValue(ident) : std::string();
    auto vit = gSegues.find(s);
    if (vit == gSegues.end() || !vit->second.count(id)) {
        nib::log("segue '" + id + "' is not known for " + classNameOf(*static_cast<Class*>(s)));
        return;
    }
    const SegueInfo info = vit->second[id];
    const std::string sbName = gVcStoryboard.count(s) ? gVcStoryboard[s] : std::string();
    void* dest = nibStoryboardController(sbName, info.dest);
    if (!dest) {
        nib::log("segue '" + id + "': could not build the destination " + info.dest);
        return;
    }
    Class sc = info.cls.empty() ? nullptr : lookUpClass(info.cls);
    bool isSegue = false;
    for (Class k = sc; k; k = k->superclass)
        if (k == gSegueCls) isSegue = true;
    if (!isSegue) sc = gSegueCls;
    void* seg = send<void*>(send<void*>(sc, "alloc"), "initWithIdentifier:source:destination:", ident, s, dest);
    autoreleaseObj(seg);
    if (responds(s, "prepareForSegue:sender:")) send(s, "prepareForSegue:sender:", seg, sender);
    send(seg, "perform");
}
void* vc_shouldPerform(void*, SEL, void*, void*) { return reinterpret_cast<void*>(1); }

struct Storyboard { Class isa; void* name; };
void* sb_withName(void* cls, SEL, void* name, void*) {
    Storyboard* sb = static_cast<Storyboard*>(allocInstance(static_cast<Class>(cls)));
    sb->name = name ? retainObj(name) : nullptr;
    return autoreleaseObj(sb);
}
void* sb_initial(void* s, SEL) {
    Storyboard* sb = static_cast<Storyboard*>(s);
    return sb->name ? nibStoryboardController(nsStringValue(sb->name), "") : nullptr;
}
void* sb_byId(void* s, SEL, void* ident) {
    Storyboard* sb = static_cast<Storyboard*>(s);
    return sb->name && ident ? nibStoryboardController(nsStringValue(sb->name), nsStringValue(ident)) : nullptr;
}

void* vc_storyboard(void* s, SEL) {
    auto it = gVcStoryboard.find(s);
    if (it == gVcStoryboard.end()) return nullptr;
    return sb_withName(gStoryboardCls, nullptr, nsStringMake(it->second), nullptr);
}
void definePlaceholderViews() {
    Class cView = gView;
    gScrollV = defineNativeClass("UIScrollView", cView, sizeof(Scroll));
    addNativeMethod(gScrollV, "contentSize", P(scroll_contentSize));
    addNativeMethod(gScrollV, "setContentSize:", P(scroll_setContentSize));
    addNativeMethod(gScrollV, "contentOffset", P(scroll_offset));
    addNativeMethod(gScrollV, "setContentOffset:", P(scroll_setOffset));
    addNativeMethod(gScrollV, "setContentOffset:animated:", P(scroll_setOffsetAnimated));
    for (const char* n : {"setDelegate:", "setShowsVerticalScrollIndicator:", "setShowsHorizontalScrollIndicator:", "setScrollEnabled:",
                          "setBounces:", "setPagingEnabled:", "setAlwaysBounceVertical:", "setContentInset:"})
        addNativeMethod(gScrollV, n, P(view_noopInt));
    // placeholders: real view classes (so addSubview: etc. stay memory-safe); behaviour is mostly missing
    gImageView = defineNativeClass("UIImageView", cView, sizeof(View));
    addNativeMethod(gImageView, "initWithImage:", P(view_initWithImage));
    addNativeMethod(gImageView, "setImage:", P(view_noopArg));
    for (const char* n : {"UINavigationBar", "UIToolbar", "UITabBar", "UIActivityIndicatorView", "UIProgressView", "UIPageControl",
                          "UIVisualEffectView", "UIWebView", "UIPickerView", "UIDatePicker", "UISearchBar", "UITableViewCell", "UICollectionViewCell",
                          "UIStackView", "WKWebView", "MKMapView", "GLKView", "MTKView"})
        defineNativeClass(n, cView, sizeof(View));
    for (const char* n : {"UITableView", "UICollectionView", "UITextView"}) defineNativeClass(n, gScrollV, sizeof(Scroll));
    for (const char* n : {"UISegmentedControl", "UISwitch", "UISlider", "UIStepper"}) defineNativeClass(n, gControl, sizeof(Control));
    defineNativeClass("UITextField", gLabel, sizeof(Label));  // shows its text; no editing yet

    gGesture = defineNativeClass("UIGestureRecognizer", lookUpClass("NSObject"), sizeof(Gesture));
    addNativeMethod(gGesture, "initWithTarget:action:", P(gr_init));
    addNativeMethod(gGesture, "setNumberOfTapsRequired:", P(gr_setTaps));
    addNativeMethod(gGesture, "view", P(gr_view));
    addNativeMethod(gGesture, "state", P(gr_state));
    for (const char* n : {"setDelegate:", "setEnabled:", "setCancelsTouchesInView:", "setNumberOfTouchesRequired:", "setMinimumPressDuration:"})
        addNativeMethod(gGesture, n, P(view_noopInt));
    gTapGesture = defineNativeClass("UITapGestureRecognizer", gGesture, sizeof(Gesture));
    for (const char* n : {"UILongPressGestureRecognizer", "UIPanGestureRecognizer", "UISwipeGestureRecognizer", "UIPinchGestureRecognizer",
                          "UIRotationGestureRecognizer"})
        defineNativeClass(n, gGesture, sizeof(Gesture));
    addNativeMethod(gView, "addGestureRecognizer:", P(view_addGesture));
    addNativeMethod(gView, "removeGestureRecognizer:", P(view_removeGesture));

    addNativeMethod(gVC, "navigationController", P(vc_nav));
    addNativeMethod(gVC, "presentedViewController", P(vc_presented));
    addNativeMethod(gVC, "presentingViewController", P(vc_presenting));
    addNativeMethod(gVC, "presentViewController:animated:completion:", P(vc_present));
    addNativeMethod(gVC, "dismissViewControllerAnimated:completion:", P(vc_dismiss));
    addNativeMethod(gVC, "initWithCoder:", P(nso_initCoder));
    addNativeMethod(gVC, "addChildViewController:", P(vc_addChild));
    addNativeMethod(gVC, "didMoveToParentViewController:", P(vc_moveNoop));
    addNativeMethod(gVC, "willMoveToParentViewController:", P(vc_moveNoop));
    addNativeMethod(gVC, "parentViewController", P(vc_parent));
    addNativeMethod(gVC, "childViewControllers", P(vc_children));

    gNavVC = defineNativeClass("UINavigationController", gVC, sizeof(Nav));
    addNativeMethod(gNavVC, "loadView", P(nav_loadView));
    addNativeMethod(gNavVC, "initWithRootViewController:", P(nav_initRoot));
    addNativeMethod(gNavVC, "pushViewController:animated:", P(nav_push));
    addNativeMethod(gNavVC, "popViewControllerAnimated:", P(nav_pop));
    addNativeMethod(gNavVC, "popToRootViewControllerAnimated:", P(nav_popToRoot));
    addNativeMethod(gNavVC, "ilayerPop:", P(nav_ilayerPop));
    addNativeMethod(gNavVC, "ilayerLeft:", P(nav_ilayerLeft));
    addNativeMethod(gNavVC, "ilayerRight:", P(nav_ilayerRight));
    {
        Class nso = lookUpClass("NSObject");
        gBarItem = defineNativeClass("UIBarButtonItem", nso, sizeof(BarItem));
        addNativeMethod(gBarItem, "init", P(bi_init));
        addNativeMethod(gBarItem, "initWithCoder:", P(bi_init));
        addNativeMethod(gBarItem, "initWithTitle:style:target:action:", P(bi_initTitle));
        addNativeMethod(gBarItem, "initWithBarButtonSystemItem:target:action:", P(bi_initSys));
        addNativeMethod(gBarItem, "initWithImage:style:target:action:", P(bi_initImage));
        addNativeMethod(gBarItem, "initWithCustomView:", P(bi_initCustom));
        addNativeMethod(gBarItem, "title", P(bi_title));
        addNativeMethod(gBarItem, "setTitle:", P(bi_setTitle));
        addNativeMethod(gBarItem, "customView", P(bi_custom));
        addNativeMethod(gBarItem, "setCustomView:", P(bi_setCustom));
        addNativeMethod(gBarItem, "isEnabled", P(bi_enabled));
        addNativeMethod(gBarItem, "setEnabled:", P(bi_setEnabled));
        addNativeMethod(gBarItem, "target", P(bi_target));
        addNativeMethod(gBarItem, "setTarget:", P(bi_setTarget));
        addNativeMethod(gBarItem, "setAction:", P(bi_setAction));
        addNativeMethod(gBarItem, "setTintColor:", P(bi_noop));
        addNativeMethod(gBarItem, "setImage:", P(bi_noop));
        addNativeMethod(gBarItem, "dealloc", P(bi_dealloc));
        gNavItem = defineNativeClass("UINavigationItem", nso, sizeof(NavItem));
        addNativeMethod(gNavItem, "initWithCoder:", P(+[](void* s, SEL) { return s; }));
        addNativeMethod(gNavItem, "title", P(ni_title));
        addNativeMethod(gNavItem, "setTitle:", P(ni_setTitle));
        addNativeMethod(gNavItem, "leftBarButtonItem", P(ni_left));
        addNativeMethod(gNavItem, "setLeftBarButtonItem:", P(ni_setLeft));
        addNativeMethod(gNavItem, "setLeftBarButtonItem:animated:", P(ni_setLeftAnim));
        addNativeMethod(gNavItem, "rightBarButtonItem", P(ni_right));
        addNativeMethod(gNavItem, "setRightBarButtonItem:", P(ni_setRight));
        addNativeMethod(gNavItem, "setRightBarButtonItem:animated:", P(ni_setRightAnim));
        addNativeMethod(gNavItem, "setLeftBarButtonItems:", P(ni_setLeftArr));
        addNativeMethod(gNavItem, "setRightBarButtonItems:", P(ni_setRightArr));
        addNativeMethod(gNavItem, "dealloc", P(ni_dealloc));
        addNativeMethod(gVC, "navigationItem", P(vc_navigationItem));
    }
    addNativeMethod(gNavVC, "viewControllers", P(nav_viewControllers));
    addNativeMethod(gNavVC, "topViewController", P(nav_top));
    addNativeMethod(gNavVC, "visibleViewController", P(nav_top));
    addNativeMethod(gNavVC, "setViewControllers:animated:", P(nav_setVCs));
    addNativeMethod(gNavVC, "setNavigationBarHidden:animated:", P(nav_setBarHidden));
    addNativeMethod(gNavVC, "dealloc", P(nav_dealloc));
    for (const char* n : {"UITabBarController", "UITableViewController", "UICollectionViewController", "UISplitViewController", "UIPageViewController"})
        defineNativeClass(n, gVC, sizeof(VC));
    {
        gIdx = defineNativeClass("NSIndexPath", lookUpClass("NSObject"), sizeof(IdxPath));
        addNativeClassMethod(gIdx, "indexPathForItem:inSection:", P(idx_collection));
        addNativeMethod(gIdx, "item", P(idx_item));
        addNativeMethod(gIdx, "section", P(idx_section));
        addNativeMethod(gIdx, "row", P(idx_item));
        Class img = defineNativeClass("UIImage", lookUpClass("NSObject"), sizeof(Img));
        addNativeMethod(img, "size", P(img_size));
        addNativeMethod(img, "scale", P(img_scale));
        for (const char* n : {"resizableImageWithCapInsets:", "stretchableImageWithLeftCapWidth:topCapHeight:", "imageWithRenderingMode:", "imageWithAlignmentRectInsets:"})
            addNativeMethod(img, n, P(img_self));
        addNativeClassMethod(img, "imageNamed:", P(img_nil));
        gAppearance = defineNativeClass("_UIAppearanceProxy", lookUpClass("NSObject"), sizeof(void*));
        addNativeClassMethod(gView, "appearance", P(app_proxy));
        for (const char* n : {"setTintColor:", "setBackgroundColor:", "setTextColor:", "setFont:", "setTitleColor:forState:", "setTitleTextAttributes:forState:", "setBackgroundImage:forState:"})
            addNativeMethod(gAppearance, n, P(view_noopArg));
        for (const char* cn : {"UICollectionView", "UITableView"}) {
            Class k = lookUpClass(cn);
            addNativeMethod(k, "setDataSource:", P(coll_setDS));
            addNativeMethod(k, "dataSource", P(coll_ds));
            addNativeMethod(k, "setDelegate:", P(coll_setDelegate));
            addNativeMethod(k, "delegate", P(coll_delegate));
            addNativeMethod(k, "reloadData", P(coll_reload));
            addNativeMethod(k, "registerClass:forCellWithReuseIdentifier:", P(coll_registerClass));
            addNativeMethod(k, "registerClass:forCellReuseIdentifier:", P(coll_registerClass));
            addNativeMethod(k, "registerNib:forCellWithReuseIdentifier:", P(view_noop));
            addNativeMethod(k, "dequeueReusableCellWithReuseIdentifier:forIndexPath:", P(coll_dequeue));
            addNativeMethod(k, "dequeueReusableCellWithIdentifier:", P(table_dequeue));
            addNativeMethod(k, "dequeueReusableCellWithIdentifier:forIndexPath:", P(table_dequeue2));
        }
        for (const char* cn : {"UICollectionViewController", "UITableViewController"}) {
            addNativeMethod(lookUpClass(cn), "collectionView", P(vc_collView));
            addNativeMethod(lookUpClass(cn), "tableView", P(vc_collView));
        }
        for (const char* n : {"setAutomaticallyAdjustsScrollViewInsets:", "setNeedsStatusBarAppearanceUpdate", "setEdgesForExtendedLayout:", "setExtendedLayoutIncludesOpaqueBars:"})
            addNativeMethod(gVC, n, P(view_noopArg));
        addNativeMethod(gButton, "setContentEdgeInsets:", P(view_noopArg));
        addNativeMethod(gLayer, "setShadowPath:", P(view_noopArg));
        addNativeMethod(gNavVC, "navigationBar", P(+[](void* s, SEL) { return static_cast<Nav*>(s)->bar; }));
    }

    {
        gSegueCls = defineNativeClass("UIStoryboardSegue", lookUpClass("NSObject"), sizeof(SegueObj));
        addNativeMethod(gSegueCls, "identifier", P(seg_ident));
        addNativeMethod(gSegueCls, "sourceViewController", P(seg_src));
        addNativeMethod(gSegueCls, "destinationViewController", P(seg_dst));
        addNativeMethod(gSegueCls, "dealloc", P(seg_dealloc));
        addNativeMethod(gSegueCls, "initWithIdentifier:source:destination:", P(seg_init));
        addNativeMethod(gSegueCls, "perform", P(seg_perform));
        Class sbc = defineNativeClass("UIStoryboard", lookUpClass("NSObject"), sizeof(Storyboard));
        gStoryboardCls = sbc;
        addNativeClassMethod(sbc, "storyboardWithName:bundle:", P(sb_withName));
        addNativeMethod(sbc, "instantiateInitialViewController", P(sb_initial));
        addNativeMethod(sbc, "instantiateViewControllerWithIdentifier:", P(sb_byId));
    }
    gAlertAction = defineNativeClass("UIAlertAction", lookUpClass("NSObject"), sizeof(AlertAction));
    addNativeClassMethod(gAlertAction, "actionWithTitle:style:handler:", P(aa_make));
    addNativeMethod(gAlertAction, "title", P(aa_title));
    addNativeMethod(gAlertAction, "style", P(aa_style));
    addNativeMethod(gAlertAction, "dealloc", P(aa_dealloc));
    gAlertVC = defineNativeClass("UIAlertController", gVC, sizeof(Alert));
    addNativeClassMethod(gAlertVC, "alertControllerWithTitle:message:preferredStyle:", P(alert_make));
    addNativeMethod(gAlertVC, "addAction:", P(alert_addAction));
    addNativeMethod(gAlertVC, "addTextFieldWithConfigurationHandler:", P(alert_noop));
    addNativeMethod(gAlertVC, "loadView", P(alert_loadView));
    addNativeMethod(gAlertVC, "ilayerAlertTap:", P(alert_tap));
    addNativeMethod(gAlertVC, "dealloc", P(alert_dealloc));
}

void defineAll() {
    Class nso = lookUpClass("NSObject");
    addNativeMethod(nso, "performSelector:withObject:afterDelay:", P(nso_performAfter));

    Class resp = defineNativeClass("UIResponder", nso, sizeof(void*));
    gColor = defineNativeClass("UIColor", nso, sizeof(Color));
    gFont = defineNativeClass("UIFont", nso, sizeof(Font));
    gView = defineNativeClass("UIView", resp, sizeof(View));
    gLabel = defineNativeClass("UILabel", gView, sizeof(Label));
    gControl = defineNativeClass("UIControl", gView, sizeof(Control));
    gButton = defineNativeClass("UIButton", gControl, sizeof(Button));
    gWindow = defineNativeClass("UIWindow", gView, sizeof(Window));
    gVC = defineNativeClass("UIViewController", resp, sizeof(VC));
    gApp = defineNativeClass("UIApplication", resp, sizeof(App));
    gScreen = defineNativeClass("UIScreen", nso, sizeof(void*));
    gDevice = defineNativeClass("UIDevice", nso, sizeof(void*));
    gTouch = defineNativeClass("UITouch", nso, sizeof(Touch));
    gEvent = defineNativeClass("UIEvent", nso, sizeof(void*));
    addNativeMethod(gEvent, "allTouches", P(ev_allTouches));
    gLayer = defineNativeClass("CALayer", nso, sizeof(Layer));
    gTimer = defineNativeClass("NSTimer", nso, sizeof(Timer));

    // UIColor
    Class cm = gColor;
    addNativeClassMethod(cm, "colorWithRed:green:blue:alpha:", P(col_rgba));
    addNativeClassMethod(cm, "colorWithWhite:alpha:", P(col_white));
    registerColorGetters<0>(cm->isa);
    addNativeMethod(cm, "CGColor", P(col_self));
    addNativeMethod(cm, "copy", P(col_self));
    addNativeMethod(cm, "colorWithAlphaComponent:", P(col_withAlpha));
    addNativeMethod(cm, "alphaComponent", P(col_alpha));

    // UIFont
    addNativeClassMethod(gFont, "systemFontOfSize:", P(font_system));
    addNativeClassMethod(gFont, "systemFontSize", P(font_sysSize));
    addNativeClassMethod(gFont, "labelFontSize", P(font_sysSize));
    addNativeClassMethod(gFont, "buttonFontSize", P(font_sysSize));
    addNativeClassMethod(gFont, "italicSystemFontOfSize:", P(font_system));
    addNativeClassMethod(gFont, "boldSystemFontOfSize:", P(font_bold));
    addNativeClassMethod(gFont, "systemFontOfSize:weight:", P(font_weight));
    addNativeClassMethod(gFont, "fontWithName:size:", P(font_named));
    addNativeClassMethod(gFont, "preferredFontForTextStyle:", P(font_preferred));
    addNativeMethod(gFont, "pointSize", P(font_size));
    addNativeMethod(gFont, "lineHeight", P(font_lineHeight));

    // UIView
    Class v = gView;
    addNativeMethod(v, "init", P(view_init));
    addNativeMethod(v, "initWithFrame:", P(view_initWithFrame));
    addNativeMethod(v, "initWithCoder:", P(nso_initCoder));
    addNativeMethod(v, "dealloc", P(view_dealloc));
    addNativeMethod(v, "frame", P(view_frame));
    addNativeMethod(v, "setFrame:", P(view_setFrame));
    addNativeMethod(v, "bounds", P(view_bounds));
    addNativeMethod(v, "setBounds:", P(view_setBounds));
    addNativeMethod(v, "center", P(view_center));
    addNativeMethod(v, "setCenter:", P(view_setCenter));
    addNativeMethod(v, "backgroundColor", P(view_bg));
    addNativeMethod(v, "setBackgroundColor:", P(view_setBg));
    addNativeMethod(v, "alpha", P(view_alpha));
    addNativeMethod(v, "setAlpha:", P(view_setAlpha));
    addNativeMethod(v, "isHidden", P(view_isHidden));
    addNativeMethod(v, "setHidden:", P(view_setHidden));
    addNativeMethod(v, "tag", P(view_tag));
    addNativeMethod(v, "setTag:", P(view_setTag));
    addNativeMethod(v, "clipsToBounds", P(view_clips));
    addNativeMethod(v, "setClipsToBounds:", P(view_setClips));
    addNativeMethod(v, "isUserInteractionEnabled", P(view_interaction));
    addNativeMethod(v, "setUserInteractionEnabled:", P(view_setInteraction));
    addNativeMethod(v, "autoresizingMask", P(view_autoresize));
    addNativeMethod(v, "setAutoresizingMask:", P(view_setAutoresize));
    addNativeMethod(v, "superview", P(view_superview));
    addNativeMethod(v, "subviews", P(view_subviews));
    addNativeMethod(v, "window", P(view_window));
    addNativeMethod(v, "addSubview:", P(view_addSubview));
    addNativeMethod(v, "removeFromSuperview", P(view_removeFromSuperview));
    addNativeMethod(v, "insertSubview:atIndex:", P(view_insertAt));
    addNativeMethod(v, "insertSubview:aboveSubview:", P(view_insertAbove));
    addNativeMethod(v, "insertSubview:belowSubview:", P(view_insertBelow));
    addNativeMethod(v, "bringSubviewToFront:", P(view_toFront));
    addNativeMethod(v, "sendSubviewToBack:", P(view_toBack));
    addNativeMethod(v, "viewWithTag:", P(view_viewWithTag));
    addNativeMethod(v, "setNeedsLayout", P(view_setNeedsLayout));
    addNativeMethod(v, "layoutIfNeeded", P(view_layoutIfNeeded));
    addNativeMethod(v, "layoutSubviews", P(view_noop));
    addNativeMethod(v, "setNeedsDisplay", P(view_noop));
    addNativeMethod(v, "didMoveToSuperview", P(view_noop));
    addNativeMethod(v, "sizeToFit", P(view_sizeToFit));
    addNativeMethod(v, "sizeThatFits:", P(view_sizeThatFits));
    addNativeMethod(v, "convertPoint:toView:", P(view_convertTo));
    addNativeMethod(v, "convertPoint:fromView:", P(view_convertFrom));
    addNativeMethod(v, "pointInside:withEvent:", P(view_pointInside));
    addNativeMethod(v, "hitTest:withEvent:", P(view_hitTest));
    addNativeMethod(v, "touchesBegan:withEvent:", P(view_touchesBegan));
    addNativeMethod(v, "touchesMoved:withEvent:", P(view_touchesMoved));
    addNativeMethod(v, "touchesEnded:withEvent:", P(view_touchesEnded));
    addNativeMethod(v, "touchesCancelled:withEvent:", P(view_touchesCancelled));
    addNativeMethod(v, "layer", P(view_layer));
    addNativeMethod(v, "setOpaque:", P(view_noopInt));
    addNativeMethod(v, "setContentMode:", P(view_noopInt));
    addNativeMethod(v, "setMultipleTouchEnabled:", P(view_noopInt));
    addNativeMethod(v, "setTranslatesAutoresizingMaskIntoConstraints:", P(view_noopInt));
    addNativeMethod(v, "setTintColor:", P(view_noopArg));
    addNativeClassMethod(v, "animateWithDuration:animations:", P(view_animate1));
    addNativeClassMethod(v, "animateWithDuration:animations:completion:", P(view_animate2));
    addNativeClassMethod(v, "animateWithDuration:delay:options:animations:completion:", P(view_animate4));

    Class l = gLayer;
    addNativeMethod(l, "cornerRadius", P(layer_radius));
    addNativeMethod(l, "setCornerRadius:", P(layer_setRadius));
    addNativeMethod(l, "borderWidth", P(layer_borderW));
    addNativeMethod(l, "setBorderWidth:", P(layer_setBorderW));
    addNativeMethod(l, "borderColor", P(layer_borderColor));
    addNativeMethod(l, "setBorderColor:", P(layer_setBorderColor));
    addNativeMethod(l, "masksToBounds", P(layer_masks));
    addNativeMethod(l, "setMasksToBounds:", P(layer_setMasks));
    addNativeMethod(l, "setShadowColor:", P(layer_noop));
    addNativeMethod(l, "setShadowOffset:", P(view_noopDouble));
    addNativeMethod(l, "setShadowOpacity:", P(view_noopDouble));
    addNativeMethod(l, "setShadowRadius:", P(view_noopDouble));

    // UILabel
    Class lb = gLabel;
    addNativeMethod(lb, "text", P(label_text));
    addNativeMethod(lb, "setText:", P(label_setText));
    addNativeMethod(lb, "font", P(label_font));
    addNativeMethod(lb, "setFont:", P(label_setFont));
    addNativeMethod(lb, "textColor", P(label_color));
    addNativeMethod(lb, "setTextColor:", P(label_setColor));
    addNativeMethod(lb, "textAlignment", P(label_align));
    addNativeMethod(lb, "setTextAlignment:", P(label_setAlign));
    addNativeMethod(lb, "numberOfLines", P(label_lines));
    addNativeMethod(lb, "setNumberOfLines:", P(label_setLines));
    addNativeMethod(lb, "setLineBreakMode:", P(view_noopInt));
    addNativeMethod(lb, "setAdjustsFontSizeToFitWidth:", P(view_noopInt));
    addNativeMethod(lb, "sizeThatFits:", P(label_sizeThatFits));
    addNativeMethod(lb, "sizeToFit", P(label_sizeToFit));

    // UIControl / UIButton
    Class c = gControl;
    addNativeMethod(c, "addTarget:action:forControlEvents:", P(ctl_addTarget));
    addNativeMethod(c, "removeTarget:action:forControlEvents:", P(ctl_removeTarget));
    addNativeMethod(c, "sendActionsForControlEvents:", P(ctl_sendActions));
    addNativeMethod(c, "isEnabled", P(ctl_isEnabled));
    addNativeMethod(c, "setEnabled:", P(ctl_setEnabled));
    addNativeMethod(c, "isHighlighted", P(ctl_isHighlighted));
    addNativeMethod(c, "setHighlighted:", P(ctl_setHighlighted));
    addNativeMethod(c, "isSelected", P(ctl_isSelected));
    addNativeMethod(c, "setSelected:", P(ctl_setSelected));
    addNativeMethod(c, "state", P(ctl_state));
    addNativeMethod(c, "touchesBegan:withEvent:", P(ctl_touchesBegan));
    addNativeMethod(c, "touchesMoved:withEvent:", P(ctl_touchesMoved));
    addNativeMethod(c, "touchesEnded:withEvent:", P(ctl_touchesEnded));
    addNativeMethod(c, "touchesCancelled:withEvent:", P(ctl_touchesCancelled));
    Class b = gButton;
    addNativeClassMethod(b, "buttonWithType:", P(btn_withType));
    addNativeMethod(b, "setTitle:forState:", P(btn_setTitle));
    addNativeMethod(b, "titleForState:", P(btn_titleFor));
    addNativeMethod(b, "currentTitle", P(btn_currentTitle));
    addNativeMethod(b, "setTitleColor:forState:", P(btn_setColor));
    addNativeMethod(b, "titleColorForState:", P(btn_colorFor));
    addNativeMethod(b, "titleLabel", P(btn_titleLabel));
    addNativeMethod(b, "buttonType", P(btn_type));
    addNativeMethod(b, "sizeThatFits:", P(btn_sizeThatFits));
    addNativeMethod(b, "sizeToFit", P(btn_sizeToFit));
    addNativeMethod(b, "setImage:forState:", P(view_noopArg));  // no UIImage yet: accepted and ignored
    addNativeMethod(b, "setBackgroundImage:forState:", P(view_noopArg));

    // UIViewController
    Class vc = gVC;
    addNativeMethod(vc, "init", P(vc_init));
    addNativeMethod(vc, "initWithNibName:bundle:", P(vc_initNib));
    addNativeMethod(vc, "loadView", P(vc_loadView));
    addNativeMethod(vc, "view", P(vc_view));
    addNativeMethod(vc, "setView:", P(vc_setView));
    addNativeMethod(vc, "isViewLoaded", P(vc_isViewLoaded));
    addNativeMethod(vc, "title", P(vc_title));
    addNativeMethod(vc, "setTitle:", P(vc_setTitle));
    addNativeMethod(vc, "viewDidLoad", P(view_noop));
    addNativeMethod(vc, "performSegueWithIdentifier:sender:", P(vc_performSegue));
    addNativeMethod(vc, "storyboard", P(vc_storyboard));
    addNativeMethod(vc, "shouldPerformSegueWithIdentifier:sender:", P(vc_shouldPerform));
    addNativeMethod(vc, "prepareForSegue:sender:", P(view_noop));
    addNativeMethod(vc, "viewWillAppear:", P(vc_noopBool));
    addNativeMethod(vc, "viewDidAppear:", P(vc_noopBool));
    addNativeMethod(vc, "viewWillDisappear:", P(vc_noopBool));
    addNativeMethod(vc, "viewDidDisappear:", P(vc_noopBool));
    addNativeMethod(vc, "dealloc", P(vc_dealloc));

    // UIWindow / UIApplication / UIScreen / UIDevice / UITouch
    Class w = gWindow;
    addNativeMethod(w, "initWithFrame:", P(win_init));
    addNativeMethod(w, "init", P(win_initScreen));
    addNativeMethod(w, "setRootViewController:", P(win_setRoot));
    addNativeMethod(w, "rootViewController", P(win_root));
    addNativeMethod(w, "makeKeyAndVisible", P(win_makeKeyAndVisible));
    addNativeMethod(w, "isKeyWindow", P(win_isKey));
    addNativeMethod(w, "screen", P(win_screen));
    addNativeMethod(w, "setWindowLevel:", P(view_noopDouble));
    Class a = gApp;
    addNativeClassMethod(a, "sharedApplication", P(app_shared));
    addNativeMethod(a, "delegate", P(app_delegate));
    addNativeMethod(a, "setDelegate:", P(app_setDelegate));
    addNativeMethod(a, "keyWindow", P(app_keyWindow));
    addNativeMethod(a, "windows", P(app_windows));
    addNativeMethod(a, "applicationState", P(app_state));
    addNativeMethod(a, "openURL:", P(app_openURL));
    addNativeMethod(a, "setStatusBarStyle:", P(view_noopInt));
    addNativeMethod(a, "setStatusBarHidden:", P(view_noopInt));
    addNativeMethod(a, "setIdleTimerDisabled:", P(view_noopInt));
    addNativeClassMethod(gScreen, "mainScreen", P(scr_main));
    addNativeMethod(gScreen, "bounds", P(scr_bounds));
    addNativeMethod(gScreen, "applicationFrame", P(scr_bounds));
    addNativeMethod(gScreen, "scale", P(scr_scale));
    addNativeMethod(gScreen, "nativeScale", P(scr_scale));
    addNativeClassMethod(gDevice, "currentDevice", P(dev_current));
    addNativeMethod(gDevice, "systemVersion", P(dev_systemVersion));
    addNativeMethod(gDevice, "name", P(dev_name));
    addNativeMethod(gDevice, "model", P(dev_name));
    addNativeMethod(gDevice, "userInterfaceIdiom", P(dev_idiom));
    addNativeMethod(gTouch, "locationInView:", P(touch_location));
    addNativeMethod(gTouch, "view", P(touch_view));
    addNativeMethod(gTouch, "phase", P(touch_phase));
    addNativeMethod(gTouch, "tapCount", P(touch_tapCount));

    definePlaceholderViews();

    // NSTimer
    addNativeClassMethod(gTimer, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", P(timer_scheduled));
    addNativeClassMethod(gTimer, "scheduledTimerWithTimeInterval:repeats:block:", P(timer_scheduledBlock));
    addNativeMethod(gTimer, "invalidate", P(timer_invalidate));
    addNativeMethod(gTimer, "isValid", P(timer_isValid));
    addNativeMethod(gTimer, "userInfo", P(timer_userInfo));
    addNativeMethod(gTimer, "dealloc", P(timer_dealloc));
}

const Rect kRectZero{0, 0, 0, 0};
const Point kPointZero{0, 0};
const Size kSizeZero{0, 0};
const double kWeights[] = {-0.8, -0.6, -0.4, 0.0, 0.23, 0.3, 0.4, 0.56, 0.62};

}  // namespace

void publishFrameForTests() { publishFrame(); }
void handleTouchForTests(int phase, double x, double y) { handleTouch(phase, x, y); }
void initUIKit() { defineAll(); }

void* uikitResolve(const std::string& s) {
    if (s == "_UIApplicationMain") return P(ilayer_UIApplicationMain);
    if (s == "__dispatch_main_q") return g_dispatchMainQ;
    if (s == "_dispatch_get_main_queue") return P(d_main_queue);
    if (s == "_dispatch_get_global_queue") return P(d_global_queue);
    if (s == "_dispatch_queue_create") return P(d_queue_create);
    if (s == "_dispatch_retain" || s == "_dispatch_release") return P(d_noop);
    if (s == "_dispatch_async") return P(d_async);
    if (s == "_dispatch_sync") return P(d_sync);
    if (s == "_dispatch_time") return P(d_time);
    if (s == "_dispatch_after") return P(d_after);
    if (s == "_dispatch_once") return P(d_once);
    if (s == "_UIGraphicsBeginImageContext") return P(ilayer_UIGraphicsBegin);
    if (s == "_UIGraphicsBeginImageContextWithOptions") return P(ilayer_UIGraphicsBeginOpts);
    if (s == "_UIGraphicsGetCurrentContext") return P(ilayer_UIGraphicsCtx);
    if (s == "_UIGraphicsGetImageFromCurrentImageContext") return P(ilayer_UIGraphicsGetImage);
    if (s == "_UIGraphicsEndImageContext") return P(ilayer_UIGraphicsEnd);
    if (s == "_UIImagePNGRepresentation" || s == "_UIImageJPEGRepresentation") return P(ilayer_UIImagePNG);
    if (s == "_objc_sync_enter" || s == "_objc_sync_exit") return P(ilayer_syncNoop);
    if (s == "_CGAffineTransformIdentity") return kAffineIdentity;
    if (s == "_CGRectMake") return P(cg_rectMake);
    if (s == "_CGPointMake") return P(cg_pointMake);
    if (s == "_CGSizeMake") return P(cg_sizeMake);
    if (s == "_CGRectGetMinX") return P(cg_minX);
    if (s == "_CGRectGetMinY") return P(cg_minY);
    if (s == "_CGRectGetMaxX") return P(cg_maxX);
    if (s == "_CGRectGetMaxY") return P(cg_maxY);
    if (s == "_CGRectGetMidX") return P(cg_midX);
    if (s == "_CGRectGetMidY") return P(cg_midY);
    if (s == "_CGRectGetWidth") return P(cg_width);
    if (s == "_CGRectGetHeight") return P(cg_height);
    if (s == "_CGRectEqualToRect") return P(cg_equal);
    if (s == "_CGRectContainsPoint") return P(cg_contains);
    if (s == "_CGRectInset") return P(cg_inset);
    if (s == "_NSStringFromCGRect") return P(ns_fromRect);
    if (s == "_NSStringFromCGPoint") return P(ns_fromPoint);
    if (s == "_NSStringFromCGSize") return P(ns_fromSize);
    if (s == "_CGRectZero") return const_cast<Rect*>(&kRectZero);
    if (s == "_CGPointZero") return const_cast<Point*>(&kPointZero);
    if (s == "_CGSizeZero") return const_cast<Size*>(&kSizeZero);
    static const char* const kWeightNames[] = {"UltraLight", "Thin", "Light", "Regular", "Medium", "Semibold", "Bold", "Heavy", "Black"};
    for (size_t i = 0; i < 9; ++i)
        if (s == std::string("_UIFontWeight") + kWeightNames[i]) return const_cast<double*>(&kWeights[i]);
    return nullptr;
}

}  // namespace ilayer::objc::detail

// ----------------------------------------------------------------- host side --

namespace ilayer::ui {
using objc::detail::H;

void hostReset() {
    objc::detail::collMap().clear();
    // Views of an unloaded program are leaked on purpose: releasing them could call its code.
    objc::detail::gWindows.clear();
    objc::detail::gPendingViews.clear();
    objc::detail::gVcNibNames.clear();
    objc::detail::gParentVC.clear();
    objc::detail::gSegues.clear();
    objc::detail::gVcStoryboard.clear();
    objc::detail::gAppObj = nullptr;
    objc::detail::gTouchView = nullptr;
    auto& h = H();
    std::lock_guard<std::mutex> lk(h.mu);
    h.events.clear();
    h.tasks.clear();
    h.quit = false;
    h.running = false;
    h.frame.clear();
    h.seq = 0;
}
void setScreenPixels(int w, int hpx) {
    auto& h = H();
    std::lock_guard<std::mutex> lk(h.mu);
    if (w <= 0 || hpx <= 0) return;
    h.widthPt = 390;
    h.scale = w / 390.0;
    h.heightPt = std::floor(hpx / h.scale);
}
bool isRunning() {
    auto& h = H();
    std::lock_guard<std::mutex> lk(h.mu);
    return h.running;
}
bool copyFrame(uint64_t after, std::vector<uint8_t>* out, uint64_t* seq) {
    auto& h = H();
    std::lock_guard<std::mutex> lk(h.mu);
    if (h.seq <= after) return false;
    *out = h.frame;
    *seq = h.seq;
    return true;
}
bool waitForFrame(uint64_t after, int timeoutMs) {
    auto& h = H();
    std::unique_lock<std::mutex> lk(h.mu);
    return h.frameCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return h.seq > after; });
}
void postTouch(int phase, double x, double y) {
    auto& h = H();
    {
        std::lock_guard<std::mutex> lk(h.mu);
        h.events.push_back({0, phase, x, y});
    }
    h.cv.notify_all();
}
void postQuit(int code) {
    auto& h = H();
    {
        std::lock_guard<std::mutex> lk(h.mu);
        h.quit = true;
        h.quitCode = code;
    }
    h.cv.notify_all();
}
void renderNow() { objc::detail::publishFrameForTests(); }
void dispatchTouchNow(int phase, double x, double y) { objc::detail::handleTouchForTests(phase, x, y); }

}  // namespace ilayer::ui
