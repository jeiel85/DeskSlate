// DirectComposition's kernel half: surfaces that swap chains present to, and channels, through which
// dcomp.dll describes a tree of visuals. No DWM draws that tree here. The process that made it
// does, into an overlay of its window that the session host puts on top of the window's surface.
#include "dcomp.hpp"

#include <linux/memfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "../boot.hpp"
#include "../image.hpp"
#include "../log.hpp"
#include "../syscall.hpp"
#include "../vm.hpp"
#include "blend.hpp"
#include "draw.hpp"
#include "internal.hpp"
#include "win32k.hpp"
#include "window.hpp"

namespace pn::win32k {

namespace {

// Resource types and property numbers, as dcomp.dll of Windows 11 24H2 (26100.4349) sends them.
enum : u32 {
    kAnimation = 2, kSurfaceRef = 41, kEffectGroup = 57, kRectangleClip = 126, kRotate = 135, kScale = 139,
    kSection = 156, kTranslate = 176, kVisual = 182,
    kColorBrush = 2022, kNineGrid = 2111, kSprite = 2164, kSurfaceBrush = 2167,  // of Windows.UI.Composition, 26H2 only
};
// 26H2 has other numbers for some of the types, and the same for properties and commands.
u32 known_type(u32 t) {
    if (g_config.build < 26300 || t == kAnimation || t == kSurfaceRef) return t;
    switch (t) {
    case 22: return kColorBrush;
    case 56: return kEffectGroup;
    case 111: return kNineGrid;
    case 125: return kRectangleClip;
    case 134: return kRotate;
    case 138: return kScale;
    case 155: return kSection;
    case 164: return kSprite;
    case 167: return kSurfaceBrush;
    case 174: return kTranslate;
    case 180: return kVisual;
    default: return t + 1000;  // none that is used here
    }
}
// Those from 26 to 31, but for Size, are of Windows.UI.Composition. What is relative is a part of the parent's size, and is added.
namespace vis { enum : u32 { OffsetX = 1, OffsetY = 2, Transform = 4, Effect = 6, Clip = 7, Content = 11, Matrix = 12, ClipRect = 13,
                             Opacity = 26, Offset = 28, Size = 29, RelativeOffset = 30, RelativeSize = 31, Visible = 38, Root = 52 }; }
// What a sprite is painted with. A brush made of a surface has the part of the surface in use, and where that is in the picture
// the brush stands for, both in whole numbers.
namespace sprite { enum : u32 { Brush = 52 }; }
namespace brush { enum : u32 { Surface = 0, From = 1, To = 2, Across = 3, Down = 4, Stretch = 5 }; }
namespace color { enum : u32 { Color = 0 }; }
// A frame around another brush, which keeps its width when the sprite is larger.
namespace grid { enum : u32 { Bottom = 0, BottomScale = 1, Hollow = 2, Left = 3, LeftScale = 4, Right = 5, RightScale = 6, Source = 7, Top = 8, TopScale = 9 }; }
// A clip with distances from the edges of its visual instead of a rectangle.
namespace clips { enum : u32 { Insets = 17, Inset = 21 }; }
// A drawn surface (type 117): its textures, and where in a section the geometry is.
namespace drawn { enum : u32 { Textures = 0, Section = 2, Offset = 3, Size = 4 }; }
namespace anim { enum : u32 { Section = 0, Offset = 1, Size = 2 }; }

u64 now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return u64(t.tv_sec) * 1000000000 + u64(t.tv_nsec);
}

struct Surface : pn::Object {
    static constexpr char kKind[] = "composition surface";
    Surface() : pn::Object(pn::ObjType::Other) { kind = kKind; }
    std::mutex mu;
    std::shared_ptr<Frame> frame;
    std::shared_ptr<Semaphore> slot;  // of the swap chain, see frame_shown
    std::weak_ptr<dxgk::Object> texture;  // that dcomp.dll made for it, see NtTokenManagerCreateCompositionTokenHandle
    void set(std::shared_ptr<Frame> f) {
        std::lock_guard lk(mu);
        frame = std::move(f);
    }
    std::shared_ptr<Frame> get() {
        std::lock_guard lk(mu);
        return frame;
    }
};
// Where the input for a visual goes. It is only there to be had.
struct InputSink : pn::Object {
    static constexpr char kKind[] = "composition input sink";
    InputSink() : pn::Object(pn::ObjType::Other) { kind = kKind; }
};
struct Target : pn::Object {
    static constexpr char kKind[] = "composition target";
    Target() : pn::Object(pn::ObjType::Other) { kind = kKind; }
    u64 hwnd = 0;
};

// What a program made in a channel: a visual, a transform, a surface... Its properties are numbered.
struct Resource {
    using Ref = std::shared_ptr<Resource>;
    struct Moving {
        Ref how;
        u64 since;
    };
    u32 type = 0;
    std::shared_ptr<pn::Object> object;  // the kernel object it stands for
    std::map<u32, i64> ints;
    std::map<u32, float> floats;
    std::map<u32, std::vector<u8>> buffers;
    std::map<u32, Ref> refs;
    std::map<u32, std::vector<Ref>> lists;
    std::map<u32, Moving> moving;            // animated floats
    std::vector<Ref> children;               // from the bottom up
    std::shared_ptr<const u8> section;       // of the type kSection
    u64 section_size = 0;

    Ref ref(u32 k) const {
        auto it = refs.find(k);
        return it == refs.end() ? nullptr : it->second;
    }
    float number(u32 k, float otherwise, u64 now, bool* moves) const;
    template <typename T, size_t N>
    std::array<T, N> several(u32 k, std::array<T, N> otherwise = {}) const {
        if (auto it = buffers.find(k); it != buffers.end() && it->second.size() >= sizeof otherwise) std::memcpy(&otherwise, it->second.data(), sizeof otherwise);
        return otherwise;
    }
    // The bytes a resource keeps in a section: {section, offset, size} at three properties.
    const u8* bytes(u32 sec, u32 offset, u32 size, u32& n) const {
        auto s = ref(sec);
        auto o = ints.find(offset), z = ints.find(size);
        if (!s || !s->section || o == ints.end() || z == ints.end()) return nullptr;
        u64 at = static_cast<u64>(o->second), len = static_cast<u64>(z->second);
        if (at > s->section_size || len > s->section_size - at) return nullptr;
        n = static_cast<u32>(len);
        return s->section.get() + at;
    }
};

// An animation is a list of segments {type, 0, start:64 in 100 ns, four floats}.
float Resource::number(u32 k, float otherwise, u64 now, bool* moves) const {
    if (auto it = moving.find(k); it != moving.end()) {
        u32 n = 0;
        const u8* p = it->second.how ? it->second.how->bytes(anim::Section, anim::Offset, anim::Size, n) : nullptr;
        u64 t = (now - it->second.since) / 100;
        const u8* at = nullptr;
        for (u32 i = 0; p && i + 32 <= n; i += 32) {
            u64 start;
            std::memcpy(&start, p + i + 8, 8);
            if (start <= t) at = p + i;
        }
        if (at) {
            u32 type;
            u64 start;
            float v[4];
            std::memcpy(&type, at, 4);
            std::memcpy(&start, at + 8, 8);
            std::memcpy(v, at + 16, 16);
            float s = static_cast<float>(t - start) / 1e7f;
            if (type != 4 && moves) *moves = true;
            if (type == 1) return ((v[0] * s + v[1]) * s + v[2]) * s + v[3];
            if (type == 2) return v[0] + v[1] * std::sin(v[2] * s + v[3]);
            if (type == 4) return v[0];
        }
    }
    auto it = floats.find(k);
    return it == floats.end() ? otherwise : it->second;
}

struct Channel : pn::Object {
    static constexpr char kKind[] = "composition channel";
    Channel() : pn::Object(pn::ObjType::Other) { kind = kKind; }
    std::mutex mu;
    u64 batch = 0, size = 0;
    u32 commits = 0;
    std::unordered_map<u32, Resource::Ref> resources;
    std::map<u64, Resource::Ref> roots;  // of the last commit, by window
    Resource::Ref get(u32 id) {
        auto it = resources.find(id);
        return it == resources.end() ? nullptr : it->second;
    }
    std::vector<u32> sheet;  // a window's picture while it is drawn
    std::shared_ptr<Event> completed;  // tells the program that a commit is on the screen
    u32 run(u64 at, u64 end);
    bool draw();  // true: something in it moves
    void tell() {
        std::shared_ptr<Event> e;
        {
            std::lock_guard lk(mu);
            e = completed;
        }
        if (!e) return;
        std::lock_guard lk(wait_mutex());
        e->set(true);
    }
};

std::mutex g_mu;  // guards the list, never held with another lock taken inside
std::vector<std::weak_ptr<Channel>> g_channels;
std::vector<std::weak_ptr<Surface>> g_drawn;  // the surfaces of the last composition token of this process
std::condition_variable g_wake;
bool g_ticking = false, g_moving = false;

template <typename T>
std::shared_ptr<T> as(const std::shared_ptr<pn::Object>& o) {
    return o && o->kind == T::kKind ? std::static_pointer_cast<T>(o) : nullptr;
}
template <typename T>
std::shared_ptr<T> object_as(u64 h) {
    HandleEntry e;
    return h && nt_success(handles().entry(h, e)) ? as<T>(e.obj) : nullptr;
}

// Runs a batch of commands and tells how many there were. A command is its number, the resource it
// is about, and arguments; most have one size.
u32 Channel::run(u64 at, u64 end) {
    constexpr u8 kSize[24] = {0, 8, 16, 24, 8, 16, 24, 24, 12, 16, 12, 24, 16, 24, 16, 16, 16, 16, 16, 16, 20, 72, 16, 12};
    u32 n = 0;
    while (at + 8 <= end) {
        const u32* p = gp<u32>(at);
        u32 op = p[0], id = p[1], size = op < 24 ? kSize[op] : 0;
        if (g_verbose >= 2) {
            std::string words;
            char b[12];
            for (u64 q = at + 4; q + 4 <= end && q < at + 48; q += 4) words += (std::snprintf(b, sizeof b, " %x", *gp<u32>(q)), b);
            logf("[dcomp] command %u:%s", op, words.c_str());
        }
        if (!size || at + size > end) {
            PN_INFO("[dcomp] command %u is not known", op);
            break;
        }
        u64 more = op == 14 ? u64(p[3]) * 8 : op == 15 ? (u64(p[3]) + 3) & ~3ull : op == 17 ? u64(p[3]) * 4 : 0;
        if (more > end - at - size) break;
        ++n;
        if (op == 2 || op == 3) {
            auto r = std::make_shared<Resource>();
            r->type = known_type(p[op == 2 ? 2 : 4]);
            if (op == 3) {
                HandleEntry e;
                if (nt_success(handles().entry(*gp<u64>(at + 8), e))) r->object = e.obj;
            }
            resources[id] = r;
        } else if (op == 4) {
            resources.erase(id);
        } else if (auto r = get(id)) {
            switch (op) {
            case 11: r->ints[p[2]] = *gp<i64>(at + 16); break;
            case 12:
                r->floats[p[2]] = *gp<float>(at + 12);
                r->moving.erase(p[2]);
                break;
            case 13: {
                HandleEntry e;
                if (nt_success(handles().entry(*gp<u64>(at + 16), e))) r->object = e.obj;
                break;
            }
            case 15:
                r->buffers[p[2]].assign(gp<u8>(at + 16), gp<u8>(at + 16) + p[3]);
                if (r->type == kVisual && p[2] == vis::Matrix) r->refs.erase(vis::Transform);
                if (r->type == kVisual && p[2] == vis::ClipRect) r->refs.erase(vis::Clip);
                break;
            case 16:
                r->refs[p[2]] = get(p[3]);
                if (r->type == kVisual && p[2] == vis::Transform) r->buffers.erase(vis::Matrix);
                if (r->type == kVisual && p[2] == vis::Clip) r->buffers.erase(vis::ClipRect);
                break;
            case 17: {
                auto& l = r->lists[p[2]];
                l.clear();
                for (u32 i = 0; i < p[3]; ++i) l.push_back(get(p[4 + i]));
                break;
            }
            case 18: r->moving[p[2]] = {get(p[3]), now_ns()}; break;
            case 20: {  // a child, in front of or behind another; without one, at the back or the front
                auto k = get(p[2]), by = get(p[4]);
                if (!k || k == r) break;
                auto& l = r->children;
                std::erase(l, k);
                auto it = std::find(l.begin(), l.end(), by);
                if (!by || it == l.end()) l.insert(p[3] ? l.begin() : l.end(), k);
                else l.insert(p[3] ? it + 1 : it, k);
                break;
            }
            case 22: break;  // the input sink of a visual, a handle: input goes to the windows
            case 23:         // a child less, or none left
                if (p[2]) std::erase(r->children, get(p[2]));
                else r->children.clear();
                break;
            default: PN_TRACE("[dcomp] command %u of %u (type %u) is not used", op, id, r->type);
            }
        }
        at += size + more;
    }
    return n;
}

// ---- drawing ------------------------------------------------------------------------------

struct Matrix {
    float a = 1, b = 0, c = 0, d = 1, x = 0, y = 0;
    // First this, then n.
    Matrix then(const Matrix& n) const {
        return {a * n.a + b * n.c, a * n.b + b * n.d, c * n.a + d * n.c, c * n.b + d * n.d,
                x * n.a + y * n.c + n.x, x * n.b + y * n.d + n.y};
    }
};
struct Box {
    float l, t, r, b;
};
Box moved(const Box& q, const Matrix& m) {
    float px[4] = {q.l, q.r, q.l, q.r}, py[4] = {q.t, q.t, q.b, q.b};
    Box o{1e9f, 1e9f, -1e9f, -1e9f};
    for (int i = 0; i < 4; ++i) {
        float X = px[i] * m.a + py[i] * m.c + m.x, Y = px[i] * m.b + py[i] * m.d + m.y;
        o = {std::min(o.l, X), std::min(o.t, Y), std::max(o.r, X), std::max(o.b, Y)};
    }
    return o;
}
Box within(const Box& p, const Box& q) { return {std::max(p.l, q.l), std::max(p.t, q.t), std::min(p.r, q.r), std::min(p.b, q.b)}; }

struct Canvas {
    u32* px;
    i32 w, h;
    u64 now;
    bool moves = false;
};

u32 scaled(u32 p, u32 k) {  // k of 256
    return ((p & 0xFF00FF) * k >> 8 & 0xFF00FF) | ((p >> 8 & 0xFF00FF) * k & 0xFF00FF00);
}

// Draws `from` of a picture at `to` (local coordinates) through m.
void picture(Canvas& cv, const Frame& f, const Box& from, const Box& to, const Matrix& m, const Box& clip, float opacity) {
    float w = to.r - to.l, h = to.b - to.t, det = m.a * m.d - m.b * m.c;
    if (w <= 0 || h <= 0 || std::fabs(det) < 1e-9f || opacity <= 0) return;
    Box at = within(within(moved(to, m), clip), {0, 0, float(cv.w), float(cv.h)});
    i32 x0 = i32(std::ceil(at.l - .5f)), x1 = i32(std::ceil(at.r - .5f)), y0 = i32(std::ceil(at.t - .5f)), y1 = i32(std::ceil(at.b - .5f));
    if (x0 >= x1 || y0 >= y1) return;
    u32 k = static_cast<u32>(std::lround(std::min(opacity, 1.f) * 256)), solid = f.opaque ? 0xFF000000 : 0;
    float sx = (from.r - from.l) / w, sy = (from.b - from.t) / h;
    bool plain = m.a == 1 && m.d == 1 && m.b == 0 && m.c == 0 && std::fabs(sx - 1) < 1e-4f && std::fabs(sy - 1) < 1e-4f;
    if (plain) {
        i32 dx = i32(std::lround(from.l - to.l - m.x)), dy = i32(std::lround(from.t - to.t - m.y));
        x0 = std::max(x0, -dx), x1 = std::min(x1, f.width - dx), y0 = std::max(y0, -dy), y1 = std::min(y1, f.height - dy);
        for (i32 y = y0; y < y1; ++y) {
            const u32* s = f.row(y + dy) + dx;
            u32* d = cv.px + size_t(y) * cv.w;
            if (k == 256) over_row(d + x0, s + x0, x1 - x0, solid);
            else
                for (i32 x = x0; x < x1; ++x) d[x] = over_one(scaled(s[x] | solid, k), d[x]);
        }
        return;
    }
    for (i32 y = y0; y < y1; ++y)
        for (i32 x = x0; x < x1; ++x) {
            float X = float(x) + .5f - m.x, Y = float(y) + .5f - m.y;
            float u = (X * m.d - Y * m.c) / det - to.l, v = (Y * m.a - X * m.b) / det - to.t;
            if (u < 0 || v < 0 || u >= w || v >= h) continue;
            i32 px = i32(from.l + u * sx), py = i32(from.t + v * sy);
            if (px < 0 || py < 0 || px >= f.width || py >= f.height) continue;
            u32 s = f.row(py)[px] | solid;
            u32& d = cv.px[size_t(y) * cv.w + x];
            d = over_one(k == 256 ? s : scaled(s, k), d);
        }
}

Matrix transform_of(const Resource& t, Canvas& cv) {
    auto n = [&](u32 k, float d = 0) { return t.number(k, d, cv.now, &cv.moves); };
    switch (t.type) {
    case kTranslate: return {1, 0, 0, 1, n(1), n(2)};
    case kScale: {
        float sx = n(1, 1), sy = n(2, 1), cx = n(3), cy = n(4);
        return {sx, 0, 0, sy, cx - cx * sx, cy - cy * sy};
    }
    case kRotate: {
        float r = n(1) * 3.14159265f / 180, cx = n(2), cy = n(3), c = std::cos(r), s = std::sin(r);
        return {c, s, -s, c, cx - cx * c + cy * s, cy - cx * s - cy * c};
    }
    }
    return {};
}

void fill(Canvas& cv, const float (&rgba)[4], const Box& to, const Matrix& m, const Box& clip, float opacity) {
    auto part = [](float v) { return static_cast<u32>(std::lround(std::clamp(v, 0.f, 1.f) * 255)); };
    const float a = rgba[3] * std::min(opacity, 1.f);
    const u32 p = part(a) << 24 | part(rgba[0] * a) << 16 | part(rgba[1] * a) << 8 | part(rgba[2] * a);
    if (!(p >> 24)) return;
    if (m.b != 0 || m.c != 0) {
        Frame one;
        one.width = one.height = 1;
        one.pixels = {p};
        return picture(cv, one, {0, 0, 1, 1}, to, m, clip, 1);
    }
    const Box at = within(within(moved(to, m), clip), {0, 0, float(cv.w), float(cv.h)});
    const i32 x0 = i32(std::ceil(at.l - .5f)), x1 = i32(std::ceil(at.r - .5f)), y0 = i32(std::ceil(at.t - .5f)), y1 = i32(std::ceil(at.b - .5f));
    for (i32 y = y0; y < y1; ++y)
        for (u32 *d = cv.px + size_t(y) * cv.w + x0, *end = d + std::max(x1 - x0, 0); d < end; ++d) *d = over_one(p, *d);
}

// The surface of a brush, the part of it in use, and that part in the picture the brush stands for.
struct Painted {
    std::shared_ptr<Frame> frame;
    Box from, to;
};
Painted painted(const Resource& b) {
    auto r = b.type == kSurfaceBrush ? b.ref(brush::Surface) : nullptr;
    auto s = r ? as<Surface>(r->object) : nullptr;
    Painted p{s ? s->get() : nullptr, {}, {}};
    if (!p.frame) return p;
    auto box = [&](u32 k, i32 cx, i32 cy) {
        auto q = b.several<i32, 4>(k, {0, 0, cx, cy});
        return Box{float(q[0]), float(q[1]), float(q[2]), float(q[3])};
    };
    p.from = box(brush::From, p.frame->width, p.frame->height);
    p.to = box(brush::To, i32(p.from.r - p.from.l), i32(p.from.b - p.from.t));
    if (p.to.r <= 0 || p.to.b <= 0) p.frame = nullptr;
    return p;
}

// Paints w by h pixels with a brush.
void paint(Canvas& cv, const Resource& b, float w, float h, const Matrix& m, const Box& clip, float opacity) {
    auto number = [&](u32 k, float d) { return b.number(k, d, cv.now, &cv.moves); };
    if (b.type == kColorBrush) {
        const auto c = b.several<float, 4>(color::Color);
        return fill(cv, {c[0], c[1], c[2], c[3]}, {0, 0, w, h}, m, clip, opacity);
    }
    if (b.type == kSurfaceBrush) {
        const Painted p = painted(b);
        if (!p.frame) return;
        // The picture as it is, as large as the sprite, as large as fits, or as small as covers it.
        const auto it = b.ints.find(brush::Stretch);
        float kx = w / p.to.r, ky = h / p.to.b;
        switch (it == b.ints.end() ? 2 : it->second) {
        case 0: kx = ky = 1; break;
        case 1: break;
        case 3: kx = ky = std::max(kx, ky); break;
        default: kx = ky = std::min(kx, ky);
        }
        const float x = (w - p.to.r * kx) * number(brush::Across, .5f), y = (h - p.to.b * ky) * number(brush::Down, .5f);
        return picture(cv, *p.frame, p.from, {x + p.to.l * kx, y + p.to.t * ky, x + p.to.r * kx, y + p.to.b * ky}, m,
                       within(clip, moved({0, 0, w, h}, m)), opacity);
    }
    auto source = b.type == kNineGrid ? b.ref(grid::Source) : nullptr;
    if (!source) return;
    const Painted p = painted(*source);
    const float l = number(grid::Left, 0), t = number(grid::Top, 0), r = number(grid::Right, 0), d = number(grid::Bottom, 0);
    const float cx = p.from.r - p.from.l, cy = p.from.b - p.from.t;
    const float fx[] = {0, l, cx - r, cx}, fy[] = {0, t, cy - d, cy};
    const float tx[] = {0, l * number(grid::LeftScale, 1), w - r * number(grid::RightScale, 1), w};
    const float ty[] = {0, t * number(grid::TopScale, 1), h - d * number(grid::BottomScale, 1), h};
    const auto hollow = b.ints.find(grid::Hollow);
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) {
            if (i == 1 && k == 1 && hollow != b.ints.end() && hollow->second) continue;
            const Box to{tx[k], ty[i], tx[k + 1], ty[i + 1]};
            if (to.l >= to.r || to.t >= to.b) continue;
            if (p.frame) picture(cv, *p.frame, {p.from.l + fx[k], p.from.t + fy[i], p.from.l + fx[k + 1], p.from.t + fy[i + 1]}, to, m, clip, opacity);
            else if (source->type == kColorBrush) {
                const auto c = source->several<float, 4>(color::Color);
                fill(cv, {c[0], c[1], c[2], c[3]}, to, m, clip, opacity);
            }
        }
}

void content(Canvas& cv, const Resource& r, const Matrix& m, const Box& clip, float opacity) {
    if (r.type == kSurfaceRef) {
        auto s = as<Surface>(r.object);
        auto f = s ? s->get() : nullptr;
        if (!f) return;
        Box all{0, 0, float(f->width), float(f->height)};
        picture(cv, *f, all, all, m, clip, opacity);
        return;
    }
    // A drawn surface: a rectangle and the part of a texture that covers it (0 to 1).
    auto l = r.lists.find(drawn::Textures);
    if (l == r.lists.end() || l->second.empty() || !l->second[0]) return;
    auto s = as<Surface>(l->second[0]->object);
    auto f = s ? s->get() : nullptr;
    u32 n = 0;
    const u8* p = r.bytes(drawn::Section, drawn::Offset, drawn::Size, n);
    if (!f || !p || n < 0x134) return;
    Box to, uv;
    std::memcpy(&to, p + 0xCC, 16);
    std::memcpy(&uv, p + 0x124, 16);
    picture(cv, *f, {uv.l * f->width, uv.t * f->height, uv.r * f->width, uv.b * f->height}, to, m, clip, opacity);
}

// cx and cy are the size of the parent.
void visual(Canvas& cv, const Resource& v, const Matrix& parent, Box clip, float opacity, float cx, float cy, int depth) {
    if (depth > 64) return;
    if (auto it = v.ints.find(vis::Visible); it != v.ints.end() && !it->second) return;
    Matrix m;
    if (auto it = v.buffers.find(vis::Matrix); it != v.buffers.end() && it->second.size() >= 64) {
        float f[16];
        std::memcpy(f, it->second.data(), 64);
        m = {f[0], f[1], f[4], f[5], f[12], f[13]};
    } else if (auto t = v.ref(vis::Transform)) {
        m = transform_of(*t, cv);
    }
    const auto offset = v.several<float, 3>(vis::Offset), part = v.several<float, 3>(vis::RelativeOffset);
    m.x += v.number(vis::OffsetX, 0, cv.now, &cv.moves) + offset[0] + part[0] * cx;
    m.y += v.number(vis::OffsetY, 0, cv.now, &cv.moves) + offset[1] + part[1] * cy;
    m = m.then(parent);
    const auto size = v.several<float, 2>(vis::Size), of = v.several<float, 2>(vis::RelativeSize);
    cx = size[0] + of[0] * cx;
    cy = size[1] + of[1] * cy;
    if (auto it = v.buffers.find(vis::ClipRect); it != v.buffers.end() && it->second.size() >= 16) {
        Box b;
        std::memcpy(&b, it->second.data(), 16);
        clip = within(clip, moved(b, m));
    } else if (auto r = v.ref(vis::Clip); r && r->type == kRectangleClip && r->ints.count(clips::Inset) && r->ints[clips::Inset]) {
        const auto q = r->several<float, 4>(clips::Insets);
        clip = within(clip, moved({q[0], q[1], cx - q[2], cy - q[3]}, m));
    } else if (r && r->type == kRectangleClip) {
        auto n = [&](u32 k, float d) { return r->number(k, d, cv.now, &cv.moves); };
        clip = within(clip, moved({n(5, -1e6f), n(6, -1e6f), n(7, 1e6f), n(8, 1e6f)}, m));
    }
    opacity *= v.number(vis::Opacity, 1, cv.now, &cv.moves);
    if (auto e = v.ref(vis::Effect); e && e->type == kEffectGroup) opacity *= e->number(1, 1, cv.now, &cv.moves);
    if (clip.l >= clip.r || clip.t >= clip.b) return;
    if (auto b = v.type == kSprite ? v.ref(sprite::Brush) : nullptr; b && cx > 0 && cy > 0) paint(cv, *b, cx, cy, m, clip, opacity);
    if (auto r = v.ref(vis::Content)) content(cv, *r, m, clip, opacity);
    for (auto& k : v.children)
        if (k) visual(cv, *k, m, clip, opacity, cx, cy, depth + 1);
}

bool Channel::draw() {
    UserGuard user;  // first, as in every service that comes here
    std::lock_guard lk(mu);
    size_t max_need = 0;
    for (auto& [hwnd, root] : roots) {
        if (!root) continue;
        Window* w = window(hwnd);
        if (!w) continue;
        i32 cx = w->client().width(), cy = w->client().height();
        if (cx <= 0 || cy <= 0 || cx > 8192 || cy > 8192) continue;
        max_need = std::max(max_need, size_t(cx) * size_t(cy));
    }
    if (max_need == 0) {
        if (!sheet.empty()) std::vector<u32>().swap(sheet);
        return false;
    }
    if (sheet.capacity() > max_need * 4 && sheet.capacity() > (256u << 10))
        std::vector<u32>(max_need, 0).swap(sheet);
    bool moves = false;
    for (auto& [hwnd, root] : roots) {
        if (!root) continue;
        Window* w = window(hwnd);
        if (!w) continue;
        i32 cx = w->client().width(), cy = w->client().height();
        if (cx <= 0 || cy <= 0 || cx > 8192 || cy > 8192) continue;
        bool all = w->over_w != cx || w->over_h != cy || !w->over;
        if (all) {
            if (w->over) shm_free(reinterpret_cast<u64>(w->over));
            w->over = gp<u32>(shm_alloc(u64(cx) * u64(cy) * 4));
            w->over_w = cx;
            w->over_h = cy;
        }
        w->top()->overlays = true;
        // Drawn aside first: only what is different from before goes to the screen.
        sheet.assign(size_t(cx) * size_t(cy), 0);
        Canvas cv{sheet.data(), cx, cy, now_ns()};
        visual(cv, *root, {}, {0, 0, float(cx), float(cy)}, 1, float(cx), float(cy), 0);
        moves |= cv.moves;
        Rect r{cx, cy, 0, 0};
        for (i32 y = 0; y < cy; ++y) {
            const u32* now = sheet.data() + size_t(y) * cx;
            u32* was = w->over + size_t(y) * cx;
            i32 a = 0, b = cx;
            if (!all) {
                if (std::memcmp(now, was, size_t(cx) * 4) == 0) continue;
                while (now[a] == was[a]) ++a;
                while (now[b - 1] == was[b - 1]) --b;
            }
            std::memcpy(was + a, now + a, size_t(b - a) * 4);
            r = {std::min(r.left, a), std::min(r.top, y), std::max(r.right, b), y + 1};
        }
        if (r.bottom > r.top) damage({w->client().left + r.left, w->client().top + r.top, w->client().left + r.right, w->client().top + r.bottom});
    }
    return moves;
}

// Draws everything again; while something moves, sixty times a second.
void redraw() {
    std::vector<std::shared_ptr<Channel>> all;
    {
        std::lock_guard lk(g_mu);
        std::erase_if(g_channels, [](auto& c) { return c.expired(); });
        for (auto& c : g_channels)
            if (auto s = c.lock()) all.push_back(s);
    }
    bool moves = false;
    for (auto& c : all) moves |= c->draw();
    std::lock_guard lk(g_mu);
    g_moving = moves;
    if (!moves) return;
    g_wake.notify_all();
    if (g_ticking) return;
    g_ticking = true;
    std::thread([] {
        for (;;) {
            {
                std::unique_lock lk(g_mu);
                g_wake.wait(lk, [] { return g_moving; });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            redraw();
        }
    }).detach();
}

// The same on a thread of its own, as DWM does it: a program that has presented goes on with its next frame. What comes
// while it draws is drawn once, afterwards.
void redraw_soon() {
    static auto& mu = *new std::mutex;
    static auto& cv = *new std::condition_variable;
    static bool wanted = false, there = false;
    std::lock_guard lk(mu);
    wanted = true;
    cv.notify_one();
    if (there) return;
    there = true;
    std::thread([] {
        for (;;) {
            {
                std::unique_lock lk(mu);
                cv.wait(lk, [] { return wanted; });
                wanted = false;
            }
            redraw();
        }
    }).detach();
}

std::vector<std::shared_ptr<Surface>> drawn_surfaces() {
    std::vector<std::shared_ptr<Surface>> all;
    std::lock_guard lk(g_mu);
    for (auto& w : g_drawn)
        if (auto s = w.lock()) all.push_back(std::move(s));
    return all;
}

}  // namespace

std::shared_ptr<Frame> shown_frame(u64 surface) {
    auto s = object_as<Surface>(surface);
    return s ? s->get() : nullptr;
}
bool show_frame(u64 surface, std::shared_ptr<Frame> f) {
    auto s = object_as<Surface>(surface);
    if (!s) return false;
    s->set(std::move(f));
    // A texture of surfaces is read where the program draws on it, which it does not while this runs.
    bool live = false;
    for (auto& d : drawn_surfaces())
        if (auto t = d->get()) live |= t->live != nullptr;
    if (live) redraw();
    else redraw_soon();
    return true;
}
// A program may wait until its swap chain takes another frame (IDXGISwapChain2::GetFrameLatencyWaitableObject): for a semaphore,
// up to 40, that DXGI makes just before the chain's surface, on the same thread. No present names it.
void frame_shown(u64 surface) {
    auto s = object_as<Surface>(surface);
    if (!s || !s->slot) return;
    std::lock_guard lk(wait_mutex());
    s->slot->add(1, nullptr);
}
void show_texture(std::shared_ptr<Frame> f) {
    const auto drawn = drawn_surfaces();
    if (!f || drawn.empty()) return;
    // One of a surface whose texture is not known: then it is the last one's.
    const bool known = std::any_of(drawn.begin(), drawn.end(), [&](auto& s) {
        auto had = s->get();
        return had && had->source == f->source;
    });
    if (!known) drawn.back()->set(std::move(f));
    redraw();
}

// ---- the services -------------------------------------------------------------------------

// NtCreateCompositionSurfaceHandle(OBJECT_ATTRIBUTES*, access, handle* out)
NTSYS(NtCreateCompositionSurfaceHandle) {
    if (!c.arg(2)) return st::INVALID_PARAMETER;
    auto s = std::make_shared<Surface>();
    if (c.th) {
        s->slot = std::exchange(c.th->chain_slot, {}).lock();
        s->texture = std::exchange(c.th->shared_picture, {});
    }
    put_word(c.arg(2), handles().insert(s, c.arg32(1)));
    return st::SUCCESS;
}
NTSYS(NtBindCompositionSurface) { return object_as<Surface>(c.arg(0)) ? st::SUCCESS : st::INVALID_HANDLE; }
NTSYS(NtUnBindCompositionSurface) { return object_as<Surface>(c.arg(0)) ? st::SUCCESS : st::INVALID_HANDLE; }

// NtTokenManagerCreateCompositionTokenHandle({surface, RECT}*, how many, of how many surfaces, ...): what was drawn on these parts
// is to be seen. dcomp.dll never asks for the token itself. It puts what a program draws into a texture, and makes another one when
// that is full; the present that follows is of one of them only. It has shared each just before it made the surface, on the same thread.
NTSYS(NtTokenManagerCreateCompositionTokenHandle) {
    const u64 parts = c.arg(0), step = programs_own(parts) ? 20 : 24;
    if (!parts || !c.arg32(1)) return st::INVALID_PARAMETER;
    std::vector<std::shared_ptr<Surface>> drawn;
    for (u64 i = 0; i < c.arg32(1); ++i) {
        auto s = object_as<Surface>(get_word(parts + i * step));
        if (!s) return st::INVALID_HANDLE;
        if (std::find(drawn.begin(), drawn.end(), s) == drawn.end()) drawn.push_back(std::move(s));
    }
    for (auto& s : drawn)
        if (auto t = s->texture.lock()) s->set(live_frame(t));
    std::lock_guard lk(g_mu);
    g_drawn.assign(drawn.begin(), drawn.end());
    return st::SUCCESS;
}

// NtDCompositionCreateChannel(handle* out, size* in out, batch** out)
NTSYS(NtDCompositionCreateChannel) {
    if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return st::INVALID_PARAMETER;
    auto ch = std::make_shared<Channel>();
    ch->size = std::clamp<u64>(get_word(c.arg(1)), 0x1000, 0x100000);
    NTSTATUS s = AddressSpace::get().allocate(ch->batch, ch->size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!nt_success(s)) return s;
    {
        std::lock_guard lk(g_mu);
        g_channels.push_back(ch);
    }
    put_word(c.arg(1), ch->size);
    put_word(c.arg(2), ch->batch);
    put_word(c.arg(0), handles().insert(ch, 0x1F0003));
    return st::SUCCESS;
}
NTSYS(NtDCompositionDestroyChannel) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    {
        std::lock_guard lk(ch->mu);
        ch->roots.clear();
        ch->resources.clear();
    }
    handles().close(c.arg(0));
    return st::SUCCESS;
}

// NtDCompositionProcessChannelBatchBuffer(channel, size, commands done* out, resources deleted* out)
NTSYS(NtDCompositionProcessChannelBatchBuffer) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    std::lock_guard lk(ch->mu);
    u32 n = ch->run(ch->batch, ch->batch + std::min<u64>(c.arg32(1), ch->size));
    if (c.arg(2)) *gp<u32>(c.arg(2)) = n;
    if (c.arg(3)) *gp<u8>(c.arg(3)) = 0;
    return st::SUCCESS;
}

// NtDCompositionCreateAndBindSharedSection(channel, resource, size, section handle* out): where
// segments of animations and geometry go.
NTSYS(NtDCompositionCreateAndBindSharedSection) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    u64 size = align_up(c.arg(2), kPage);
    if (!size || size > 0x4000000 || !c.arg(3)) return st::INVALID_PARAMETER;
    auto sec = std::make_shared<Section>();
    sec->size = size;
    sec->prot = PAGE_READWRITE;
    sec->attrs = 0x8000000;  // SEC_COMMIT
    sec->fd = static_cast<int>(syscall(SYS_memfd_create, "dcomp", MFD_CLOEXEC));
    if (sec->fd < 0 || ftruncate(sec->fd, static_cast<off_t>(size)) != 0) return st::NO_MEMORY;
    void* view = mmap(nullptr, size, PROT_READ, MAP_SHARED, sec->fd, 0);
    if (view == MAP_FAILED) return st::NO_MEMORY;
    std::shared_ptr<const u8> keep(static_cast<const u8*>(view), [size](const u8* p) { munmap(const_cast<u8*>(p), size); });
    std::lock_guard lk(ch->mu);
    auto r = ch->get(c.arg32(1));
    if (!r) return st::INVALID_PARAMETER;
    r->section = std::move(keep);
    r->section_size = size;
    put_word(c.arg(3), handles().insert(sec, 0xF001F));
    return st::SUCCESS;
}

// NtDCompositionCommitChannel(channel, batch id* out, ?* out, ...)
NTSYS(NtDCompositionCommitChannel) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    {
        std::lock_guard lk(ch->mu);
        ++ch->commits;
        for (auto& [id, r] : ch->resources)
            if (auto t = as<Target>(r->object)) ch->roots[t->hwnd] = r->ref(vis::Root);
        if (c.arg(1)) *gp<u32>(c.arg(1)) = ch->commits;
        if (c.arg(2)) *gp<u32>(c.arg(2)) = 0;
    }
    redraw();
    ch->tell();
    return st::SUCCESS;
}

// NtDCompositionSetChannelCommitCompletionEvent(channel, event or 0). Office draws the next picture only when this has come.
NTSYS(NtDCompositionSetChannelCommitCompletionEvent) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    std::shared_ptr<Event> event;
    if (c.arg(1)) {
        NTSTATUS s;
        event = ref_as<Event>(c.arg(1), pn::ObjType::Event, s);
        if (!event) return s;
    }
    bool before;
    {
        std::lock_guard lk(ch->mu);
        ch->completed = std::move(event);
        before = ch->commits;
    }
    if (before) ch->tell();  // what was committed before is on the screen already
    return st::SUCCESS;
}

// NtDCompositionGetBatchId(channel, which, id* out)
NTSYS(NtDCompositionGetBatchId) {
    auto ch = object_as<Channel>(c.arg(0));
    if (!ch) return st::INVALID_HANDLE;
    if (c.arg(2)) *gp<u32>(c.arg(2)) = ch->commits;
    return st::SUCCESS;
}
NTSYS(NtDCompositionWaitForChannel) { return st::SUCCESS; }  // a commit is drawn before it returns
NTSYS(NtDCompositionSynchronize) { return st::SUCCESS; }

// NtDCompositionGetFrameStatistics({last frame, rate {60, 1}, now, frequency, next frame}* out, ...)
NTSYS(NtDCompositionGetFrameStatistics) {
    if (u64 p = c.arg(0)) {
        u64 now = performance_counter(), second = performance_frequency(), frame = second / 60;
        *gp<u64>(p) = now / frame * frame;
        *gp<u32>(p + 8) = 60;
        *gp<u32>(p + 0xC) = 1;
        *gp<u64>(p + 0x10) = now;
        *gp<u64>(p + 0x18) = second;
        *gp<u64>(p + 0x20) = (now / frame + 1) * frame;
    }
    return st::SUCCESS;
}

// NtCreateCompositionInputSink({u32 size; u64 kind@8; u64 hwnd@0x10...}, handle* out, 8, 0). Office's windows are not
// drawn without one: it gives up the target it has just made.
NTSYS(NtCreateCompositionInputSink) {
    if (!c.arg(0) || !c.arg(1)) return st::INVALID_PARAMETER;
    put_word(c.arg(1), handles().insert(std::make_shared<InputSink>(), 0x1F0003));
    return st::SUCCESS;
}

// NtUserCreateDCompositionHwndTarget(hwnd, topmost, handle* out)
NTSYS(NtUserCreateDCompositionHwndTarget) {
    if (!window(c.arg(0)) || !c.arg(2)) return 0;
    auto t = std::make_shared<Target>();
    t->hwnd = c.arg(0);
    put_word(c.arg(2), handles().insert(t, 0x1F0003));
    return 1;
}
NTSYS(NtUserDestroyDCompositionHwndTarget) { return 1; }

}  // namespace pn::win32k
