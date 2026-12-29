// A window drawn with Windows.UI.Composition, as Office does it: a desktop window target, and in it sprites painted with colours and
// with a surface that Direct3D draws on. Windows itself prints the same as far as "drawn"; the colours after it are those that the
// documentation of the interfaces asks for.
#include <windows.h>
#include <d3d11.h>
#include <cstdio>

struct Vec2 { float x, y; };
struct Vec3 { float x, y, z; };
struct Color { BYTE a, r, g, b; };
struct Queue { DWORD size; int thread, apartment; };

static constexpr GUID kCompositor{0xB403CA50, 0x7F8C, 0x4E83, {0x98, 0x5F, 0xCC, 0x45, 0x06, 0x00, 0x36, 0xD8}};
static constexpr GUID kCompositorInterop{0x25297D5C, 0x3AD4, 0x4C9C, {0xB5, 0xCF, 0xE3, 0x6A, 0x38, 0x51, 0x23, 0x30}};
static constexpr GUID kDesktopInterop{0x29E691FA, 0x4567, 0x4DCA, {0xB3, 0x19, 0xD0, 0xF2, 0x07, 0xEB, 0x68, 0x07}};
static constexpr GUID kTarget{0xA1BEA8BA, 0xD726, 0x4663, {0x81, 0x29, 0x6B, 0x5E, 0x79, 0x27, 0xFF, 0xA6}};
static constexpr GUID kVisual{0x117E202D, 0xA859, 0x4C89, {0x87, 0x3B, 0xC2, 0xAA, 0x56, 0x67, 0x88, 0xE3}};
static constexpr GUID kVisual2{0x3052B611, 0x56C3, 0x4C3E, {0x8B, 0xF3, 0xF6, 0xE1, 0xAD, 0x47, 0x3F, 0x06}};
static constexpr GUID kVisual3{0x30BE580D, 0xF4B6, 0x4AB7, {0x80, 0xDD, 0x37, 0x38, 0xCB, 0xAC, 0x9F, 0x2C}};
static constexpr GUID kContainer{0x02F6BC74, 0xED20, 0x4773, {0xAF, 0xE6, 0xD4, 0x9B, 0x4A, 0x93, 0xDB, 0x32}};
static constexpr GUID kClip{0x1CCD2A52, 0xCFC7, 0x4ACE, {0x99, 0x83, 0x14, 0x6B, 0xB8, 0xEB, 0x6A, 0x3C}};
static constexpr GUID kCompositor2{0x735081DC, 0x5E24, 0x45DA, {0xA3, 0x8F, 0xE3, 0x2C, 0xC3, 0x49, 0xA9, 0xA0}};
static constexpr GUID kCompositor5{0x48EA31AD, 0x7FCD, 0x4076, {0xA7, 0x9C, 0x90, 0xCC, 0x4B, 0x85, 0x2C, 0x9B}};
static constexpr GUID kAsyncInfo{0x00000036, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static constexpr GUID kBrush{0xAB0D7608, 0x30C0, 0x40E9, {0xB5, 0x68, 0xB6, 0x0A, 0x6B, 0xD1, 0xFB, 0x46}};
static constexpr GUID kSurface{0x1527540D, 0x42C7, 0x47A6, {0xA4, 0x08, 0x66, 0x8F, 0x79, 0xA9, 0x0D, 0xFB}};
static constexpr GUID kDrawing{0xFD04E6E3, 0xFE0C, 0x4C3C, {0xAB, 0x19, 0xA0, 0x76, 0x01, 0xA5, 0x76, 0xEE}};
static constexpr GUID kTexture{0x6F15AAF2, 0xD208, 0x4E89, {0x9A, 0xB4, 0x48, 0x95, 0x35, 0xD3, 0x4F, 0x9C}};

// Calls a method by its place in the interface; those of a WinRT interface begin at 6.
template <typename... A>
static HRESULT call(void* o, int slot, A... a) {
    return o ? (*reinterpret_cast<HRESULT(__stdcall***)(void*, A...)>(o))[slot](o, a...) : E_POINTER;
}
static void* as(void* o, const GUID& id) {
    void* r = nullptr;
    call(o, 0, &id, &r);
    return r;
}

static void pump(int ms) {
    for (const DWORD end = GetTickCount() + ms; GetTickCount() < end; Sleep(5))
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
}
static void see(const char* what, int x, int y) {
    HDC s = GetDC(nullptr);
    const COLORREF c = GetPixel(s, 50 + x, 50 + y);
    auto near8 = [](int v) { return v > 251 ? 255 : (v + 4) & ~7; };  // how a blend is rounded does not matter
    printf("%s: %02x %02x %02x\n", what, near8(GetRValue(c)), near8(GetGValue(c)), near8(GetBValue(c)));
    ReleaseDC(nullptr, s);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    WNDCLASSW k{};
    k.lpfnWndProc = DefWindowProcW;
    k.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    k.lpszClassName = L"compose";
    RegisterClassW(&k);
    CreateWindowExW(WS_EX_TOPMOST, L"compose", L"", WS_POPUP | WS_VISIBLE, 0, 0, 600, 600, nullptr, nullptr, nullptr, nullptr);
    pump(50);
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP, L"compose", L"", WS_POPUP | WS_VISIBLE, 50, 50, 500, 500, nullptr, nullptr, nullptr, nullptr);
    pump(50);

    HMODULE base = LoadLibraryW(L"combase.dll"), messaging = LoadLibraryW(L"CoreMessaging.dll");
    auto init = reinterpret_cast<HRESULT(WINAPI*)(int)>(GetProcAddress(base, "RoInitialize"));
    auto text = reinterpret_cast<HRESULT(WINAPI*)(const wchar_t*, UINT32, void**)>(GetProcAddress(base, "WindowsCreateString"));
    auto activate = reinterpret_cast<HRESULT(WINAPI*)(void*, void**)>(GetProcAddress(base, "RoActivateInstance"));
    auto queue = reinterpret_cast<HRESULT(WINAPI*)(Queue, void**)>(GetProcAddress(messaging, "CreateDispatcherQueueController"));
    init(0);
    void *controller = nullptr, *name = nullptr, *made = nullptr;
    printf("queue: %08lx\n", queue({sizeof(Queue), 2, 2}, &controller));
    static constexpr wchar_t kName[] = L"Windows.UI.Composition.Compositor";
    text(kName, ARRAYSIZE(kName) - 1, &name);
    printf("compositor: %08lx\n", activate(name, &made));
    void *compositor = as(made, kCompositor), *target = nullptr, *root = nullptr, *children = nullptr;
    printf("target: %08lx\n", call(as(made, kDesktopInterop), 3, w, BOOL(FALSE), &target));
    call(compositor, 6 + 3, &root);
    printf("root: %08lx\n", call(as(target, kTarget), 6 + 1, as(root, kVisual)));
    call(root, 6 + 0, &children);

    auto sprite = [&](float x, float y, float cx, float cy, void* brush) {
        void* s = nullptr;
        call(compositor, 6 + 16, &s);
        call(s, 6 + 1, as(brush, kBrush));
        void* v = as(s, kVisual);
        call(v, 6 + 15, Vec3{x, y, 0});
        call(v, 6 + 30, Vec2{cx, cy});
        call(children, 6 + 3, v);
        return v;
    };
    auto color = [&](Color c) {
        void* b = nullptr;
        call(compositor, 6 + 2, c, &b);
        return b;
    };
    sprite(0, 0, 200, 100, color({255, 255, 0, 0}));
    sprite(100, 0, 100, 100, color({128, 0, 0, 255}));
    call(sprite(200, 0, 100, 100, color({255, 0, 0, 0})), 6 + 17, 0.5f);

    // One with a size of its own, and what is sized and placed as parts of it.
    void* box = nullptr;
    call(compositor, 6 + 3, &box);
    call(as(box, kVisual), 6 + 15, Vec3{300, 0, 0});
    call(as(box, kVisual), 6 + 30, Vec2{100, 100});
    call(children, 6 + 3, as(box, kVisual));
    void *all = children, *inside = nullptr;
    call(as(box, kContainer), 6 + 0, &inside);
    children = inside;
    void* part = sprite(0, 0, 0, 0, color({255, 0, 128, 0}));
    call(as(part, kVisual2), 6 + 3, Vec3{.5f, .25f, 0});
    call(as(part, kVisual2), 6 + 5, Vec2{.5f, .5f});
    children = all;
    // And one whose parts were all taken away again, but for the last.
    void* emptied = nullptr;
    call(compositor, 6 + 3, &emptied);
    call(children, 6 + 3, as(emptied, kVisual));
    inside = nullptr;
    call(as(emptied, kContainer), 6 + 0, &inside);
    children = inside;
    sprite(0, 400, 100, 100, color({255, 0, 0, 255}));
    call(inside, 6 + 6);
    sprite(100, 400, 100, 100, color({255, 0, 255, 0}));
    children = all;
    void* clip = nullptr;
    call(compositor, 6 + 10, 10.f, 20.f, 30.f, 40.f, &clip);  // left, top, right, bottom
    call(sprite(400, 0, 100, 100, color({255, 0, 0, 128})), 6 + 9, as(clip, kClip));
    call(sprite(0, 0, 100, 100, color({255, 1, 2, 3})), 6 + 13, BYTE(0));  // not to be seen
    call(as(sprite(400, 100, 100, 100, color({255, 128, 0, 128})), kVisual3), 6 + 1, BYTE(0));  // seen, but not by the mouse

    // A surface: a frame of ten blue pixels, and in it the left half green and the other one yellow.
    ID3D11Device* d3d = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, &context);
    void *graphics = nullptr, *surface = nullptr;
    if (SUCCEEDED(hr)) hr = call(as(made, kCompositorInterop), 5, d3d, &graphics);
    if (SUCCEEDED(hr)) hr = call(graphics, 6 + 0, Vec2{100, 100}, 87 /* B8G8R8A8 */, 1 /* premultiplied */, &surface);
    printf("surface: %08lx\n", hr);
    void* drawing = as(surface, kDrawing);
    ID3D11Texture2D* texture = nullptr;
    POINT at{};
    hr = call(drawing, 3, static_cast<const RECT*>(nullptr), &kTexture, &texture, &at);
    if (SUCCEEDED(hr)) {
        static DWORD bits[100 * 100];
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                bits[y * 100 + x] = x < 10 || y < 10 || x >= 90 || y >= 90 ? 0xFF0000FF : x < 50 ? 0xFF00FF00 : 0xFFFFFF00;
        const D3D11_BOX to{UINT(at.x), UINT(at.y), 0, UINT(at.x) + 100, UINT(at.y) + 100, 1};
        context->UpdateSubresource(texture, 0, &to, bits, 400, 0);
        texture->Release();
        hr = call(drawing, 4);
    }
    printf("drawn: %08lx\n", hr);
    // Stretched as little as fits by itself (2); 1 fills the sprite, 0 leaves the picture as it is.
    auto picture = [&](int stretch, float across, float down) {
        void* b = nullptr;
        call(compositor, 6 + 18, as(surface, kSurface), &b);
        if (stretch != 2) call(b, 6 + 5, stretch);
        call(b, 6 + 3, across);
        call(b, 6 + 9, down);
        return b;
    };
    sprite(0, 100, 200, 100, picture(2, .5f, .5f));
    sprite(200, 100, 200, 100, picture(1, .5f, .5f));
    sprite(0, 200, 200, 200, picture(0, 0, 1));
    // The frame stays ten pixels wide, whatever the size.
    void* grid = nullptr;
    call(as(made, kCompositor2), 6 + 8, &grid);
    call(grid, 6 + 20, 10.f);
    call(grid, 6 + 15, as(picture(1, .5f, .5f), kBrush));
    sprite(200, 200, 300, 200, grid);

    // More than one texture holds: the second large one gets another, and what is drawn with it is still in the first. Once with
    // Microsoft's software renderer and once with the GPU, where there is one.
    auto plain = [&](ID3D11Device* device, void* from, UINT size, DWORD fill) -> void* {
        void* made_of = nullptr;
        call(from, 6 + 0, Vec2{float(size), float(size)}, 87, 1, &made_of);
        void* on = as(made_of, kDrawing);
        ID3D11Texture2D* t = nullptr;
        POINT where{};
        if (FAILED(call(on, 3, static_cast<const RECT*>(nullptr), &kTexture, &t, &where))) return nullptr;
        ID3D11DeviceContext* now = nullptr;
        device->GetImmediateContext(&now);
        auto* bits = static_cast<DWORD*>(HeapAlloc(GetProcessHeap(), 0, size * size * 4));
        for (UINT i = 0; i < size * size; ++i) bits[i] = fill;
        const D3D11_BOX to{UINT(where.x), UINT(where.y), 0, UINT(where.x) + size, UINT(where.y) + size, 1};
        now->UpdateSubresource(t, 0, &to, bits, size * 4, 0);
        HeapFree(GetProcessHeap(), 0, bits);
        now->Release();
        t->Release();
        call(on, 4);
        void* b = nullptr;
        call(compositor, 6 + 18, as(made_of, kSurface), &b);
        call(b, 6 + 5, 1);
        return b;
    };
    for (int gpu = 0; gpu < 2; ++gpu) {
        ID3D11Device* device = nullptr;
        if (gpu) D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
        if (!device) device = d3d;
        void* own = nullptr;
        call(as(made, kCompositorInterop), 5, device, &own);
        const float x = 300 + 100.f * gpu;
        sprite(x, 400, 30, 30, plain(device, own, 700, 0xFFFF0000));
        pump(300);
        void *large = plain(device, own, 700, 0xFF00FF00), *small = plain(device, own, 100, 0xFF0000FF);
        sprite(x + 30, 400, 30, 30, large);
        sprite(x + 60, 400, 30, 30, small);
    }

    // To be told when what was committed is on the screen. Office waits for it, without a limit, before it shows its first window.
    for (int i = 0; i < 2; ++i) {
        void* done = nullptr;
        printf("commit: %08lx\n", call(as(made, kCompositor5), 6 + 19, &done));
        void* state = as(done, kAsyncInfo);
        int status = 0;  // 1: completed
        for (int ms = 0; ms < 3000 && !status; ms += 10) {
            pump(10);
            call(state, 6 + 1, &status);
        }
        printf("on the screen: %d\n", status);
    }

    pump(1000);
    see("a colour", 50, 50);
    see("one that lets the other through", 150, 50);
    see("half opaque", 250, 50);
    see("before a part of a box", 325, 50);
    see("a part of a box", 375, 50);
    see("below it", 375, 80);
    see("taken away", 50, 450);
    see("put there after that", 150, 450);
    see("clipped, left", 405, 50);
    see("clipped, inside", 412, 22);
    see("clipped, right", 475, 30);
    see("clipped, below", 450, 65);
    see("not for the mouse", 450, 150);
    see("fitted, beside", 25, 150);
    see("fitted, its edge", 55, 150);
    see("fitted, left", 75, 150);
    see("fitted, right", 125, 150);
    see("filled, its edge", 215, 150);
    see("filled, left", 250, 150);
    see("filled, right", 350, 150);
    see("as it is, above", 50, 250);
    see("as it is, its edge", 5, 350);
    see("as it is, left", 25, 350);
    see("as it is, beside", 150, 350);
    see("in a frame, its edge", 205, 300);
    see("in a frame, left", 215, 215);
    see("in a frame, right", 485, 385);
    see("in a frame, its corner", 495, 395);
    see("nothing", 250, 450);
    for (int gpu = 0; gpu < 2; ++gpu) {
        see("a large one", 315 + 100 * gpu, 415);
        see("another", 345 + 100 * gpu, 415);
        see("a small one with it", 375 + 100 * gpu, 415);
    }
}
