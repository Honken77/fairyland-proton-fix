// fairyfix: dinput.dll proxy for Fairyland Online (Steam 4766410) under Wine/Proton.
//
// The game draws its 2D art through Direct2D built-in effects (ChromaKey, ColorMatrix,
// Tint, Composite, Premultiply). Wine's d2d1 does not have ChromaKey/Tint and its
// DrawImage() cannot render effect output at all ("Unhandled image"), so the game
// crashes on its first keyed draw. This DLL redirects the game's CreateEffect calls for
// those five effects to CPU stand-ins whose output image turns into a real Wine bitmap
// when DrawImage() asks it for ID2D1Bitmap.
//
// Load: put dinput.dll next to the exe, launch option WINEDLLOVERRIDES="dinput=n,b" %command%
// Log:  fairyfix.log next to the exe (FAIRYFIX_VERBOSE=1 for more).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <d3d11_1.h>
#include <d3dcommon.h>

// ---------------------------------------------------------------- minimal D2D types
struct SizeU { UINT32 w, h; };
struct PixFmt { UINT32 format, alpha; };           // DXGI_FORMAT, D2D1_ALPHA_MODE
struct BmpProps1 { PixFmt fmt; float dpix, dpiy; UINT32 options; void *colorctx; };
struct MappedRect { UINT32 pitch; BYTE *bits; };

enum { DXGI_B8G8R8A8 = 87, DXGI_R8G8B8A8 = 28 };
enum { ALPHA_UNKNOWN = 0, ALPHA_PREMUL = 1, ALPHA_STRAIGHT = 2, ALPHA_IGNORE = 3 };
enum { OPT_TARGET = 1, OPT_CANNOT_DRAW = 2, OPT_CPU_READ = 4 };

static const GUID IID_IUnknown_     = {0x00000000,0x0000,0x0000,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID IID_ID2D1Resource_= {0x2cd90691,0x12e2,0x11dc,{0x9f,0xed,0x00,0x11,0x43,0xa0,0x55,0xf9}};
static const GUID IID_ID2D1Image_   = {0x65019f75,0x8da2,0x497c,{0xb3,0x2c,0xdf,0xa3,0x4e,0x48,0xed,0xe6}};
static const GUID IID_ID2D1Bitmap_  = {0xa2296057,0xea42,0x4099,{0x98,0x3b,0x53,0x9f,0xb6,0x50,0x54,0x26}};
static const GUID IID_ID2D1Bitmap1_ = {0xa898a84c,0x3873,0x4588,{0xb0,0x8b,0xeb,0xbf,0x97,0x8d,0xf0,0x41}};

static const GUID CLSID_ChromaKey   = {0x74c01f5b,0x2a0d,0x408c,{0x88,0xe2,0xc7,0xa3,0xc7,0x19,0x77,0x42}};
static const GUID CLSID_ColorMatrix = {0x921f03d6,0x641c,0x47df,{0x85,0x2d,0xb4,0xbb,0x61,0x53,0xae,0x11}};
static const GUID CLSID_Tint        = {0x36312b17,0xf7dd,0x4014,{0x91,0x5d,0xff,0xca,0x76,0x8c,0xf2,0x11}};
static const GUID CLSID_Composite   = {0x48fc9f51,0xf6ac,0x48f1,{0x8b,0x58,0x3b,0x28,0xac,0x46,0xf7,0x6d}};
static const GUID CLSID_Premultiply = {0x06eab419,0xdeed,0x4018,{0x80,0xd2,0x3e,0x1d,0x47,0x1a,0xde,0xb2}};

// raw vtable call helpers (indices verified against the game's own calls / Wine)
#define VT(obj) (*(void ***)(obj))
typedef ULONG  (__stdcall *fn_AddRef)(void *);
typedef HRESULT(__stdcall *fn_QI)(void *, const GUID *, void **);
static ULONG  AddRefP(void *o)  { return ((fn_AddRef)VT(o)[1])(o); }
static ULONG  ReleaseP(void *o) { return ((fn_AddRef)VT(o)[2])(o); }
static HRESULT QIP(void *o, const GUID &g, void **out) { return ((fn_QI)VT(o)[0])(o, &g, out); }

// ID2D1Bitmap(1)
typedef SizeU  *(__stdcall *fn_GetPixelSize)(void *, SizeU *);
typedef PixFmt *(__stdcall *fn_GetPixelFormat)(void *, PixFmt *);
typedef void   (__stdcall *fn_GetDpi)(void *, float *, float *);
typedef HRESULT(__stdcall *fn_CopyFromBitmap)(void *, const void *, void *, const void *);
typedef HRESULT(__stdcall *fn_CopyFromRT)(void *, const void *, void *, const void *);
typedef HRESULT(__stdcall *fn_CopyFromMemory)(void *, const void *, const void *, UINT32);
typedef UINT32 (__stdcall *fn_GetOptions)(void *);
typedef HRESULT(__stdcall *fn_Map)(void *, UINT32, MappedRect *);
typedef HRESULT(__stdcall *fn_Unmap)(void *);
enum { BMP_GetFactory = 3, BMP_GetPixelSize = 5, BMP_GetPixelFormat = 6, BMP_GetDpi = 7,
       BMP_CopyFromBitmap = 8, BMP_CopyFromRT = 9, BMP_CopyFromMemory = 10,
       BMP_GetOptions = 12, BMP_Map = 14, BMP_Unmap = 15 };
// ID2D1DeviceContext
typedef HRESULT(__stdcall *fn_CreateBitmap1)(void *, SizeU, const void *, UINT32, const BmpProps1 *, void **);
typedef HRESULT(__stdcall *fn_CreateEffect)(void *, const GUID *, void **);
typedef void   (__stdcall *fn_GetFactory)(void *, void **);
enum { CTX_GetFactory = 3, CTX_CreateBitmap1 = 57, CTX_CreateEffect = 63 };

// ---------------------------------------------------------------- logging
static FILE *g_log;
static bool g_verbose;
static void logf(const char *fmt, ...)
{
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

// ---------------------------------------------------------------- CPU images
struct Img {                       // premultiplied BGRA, 4 floats would be overkill
    UINT32 w = 0, h = 0;
    float dpix = 96.f, dpiy = 96.f;
    std::vector<uint32_t> px;      // 0xAARRGGBB in memory order B,G,R,A
};
typedef std::shared_ptr<Img> ImgP;

static inline void unpack(uint32_t p, float c[4])
{
    c[0] = ((p >> 16) & 255) / 255.f; c[1] = ((p >> 8) & 255) / 255.f;
    c[2] = (p & 255) / 255.f;         c[3] = (p >> 24) / 255.f;          // r g b a
}
static inline uint32_t pack(const float c[4])
{
    auto q = [](float v) -> uint32_t { v = v < 0 ? 0 : v > 1 ? 1 : v; return (uint32_t)(v * 255.f + 0.5f); };
    float a = c[3] < 0 ? 0 : c[3] > 1 ? 1 : c[3];
    float r = std::min(c[0], a), g = std::min(c[1], a), b = std::min(c[2], a); // keep valid premul
    return (q(a) << 24) | (q(r) << 16) | (q(g) << 8) | q(b);
}

// ---------------------------------------------------------------- state
static void *g_ctx;                // device context the effects were created on
static std::unordered_map<void *, uint32_t> g_gen;  // bitmap -> content generation
static uint32_t g_uncached_counter;

struct CacheEntry { ImgP img; void *gpu = nullptr; void *held = nullptr; uint64_t last = 0; };
static std::unordered_map<std::string, CacheEntry> g_cache;
static size_t g_cache_bytes;
static uint64_t g_tick;
static struct { uint64_t evals, hits, readbacks, uploads, rb_us, ev_us; } g_st;
static DWORD g_last_stat;
static uint64_t g_gpu_passes;

static void cache_trim()
{
    const size_t LIMIT = 384u << 20;
    if (g_cache_bytes <= LIMIT && g_cache.size() < 30000) return;
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto &e : g_cache) v.push_back({e.second.last, e.first});
    std::sort(v.begin(), v.end());
    size_t drop = v.size() / 2;
    for (size_t i = 0; i < drop; i++) {
        auto it = g_cache.find(v[i].second);
        if (it->second.gpu) ReleaseP(it->second.gpu);
        if (it->second.held) ReleaseP(it->second.held);
        g_cache_bytes -= it->second.img ? it->second.img->px.size() * 4 : 0;
        g_cache.erase(it);
    }
    logf("cache trimmed to %u entries, %u MB", (unsigned)g_cache.size(), (unsigned)(g_cache_bytes >> 20));
}

static void stats_maybe()
{
    DWORD now = GetTickCount();
    if (now - g_last_stat < 10000) return;
    g_last_stat = now;
    logf("stats: gpu passes %llu, cpu evals %llu, cache hits %llu, gpu readbacks %llu (%llu ms), uploads %llu, cpu eval %llu ms, cache %u entries %u MB",
         g_gpu_passes, g_st.evals, g_st.hits, g_st.readbacks, g_st.rb_us / 1000, g_st.uploads, g_st.ev_us / 1000,
         (unsigned)g_cache.size(), (unsigned)(g_cache_bytes >> 20));
}

static uint64_t now_us()
{
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return (uint64_t)(c.QuadPart * 1000000 / f.QuadPart);
}

// ---------------------------------------------------------------- bitmap vtable hooks (content generations)
static fn_CopyFromBitmap o_CopyFromBitmap;
static fn_CopyFromRT o_CopyFromRT;
static fn_CopyFromMemory o_CopyFromMemory;
static HRESULT __stdcall h_CopyFromBitmap(void *t, const void *a, void *b, const void *c) { g_gen[t]++; return o_CopyFromBitmap(t, a, b, c); }
static HRESULT __stdcall h_CopyFromRT(void *t, const void *a, void *b, const void *c) { g_gen[t]++; return o_CopyFromRT(t, a, b, c); }
static HRESULT __stdcall h_CopyFromMemory(void *t, const void *a, const void *b, UINT32 c) { g_gen[t]++; return o_CopyFromMemory(t, a, b, c); }

static void **g_hooked_bmp_vtbl;
static void hook_bitmap_vtbl(void *bmp)
{
    void **vt = VT(bmp);
    if (vt == g_hooked_bmp_vtbl || g_hooked_bmp_vtbl) return;   // Wine uses one vtable for all bitmaps
    DWORD old;
    if (!VirtualProtect(vt, 16 * sizeof(void *), PAGE_READWRITE, &old)) { logf("VirtualProtect on bitmap vtable failed"); return; }
    o_CopyFromBitmap = (fn_CopyFromBitmap)vt[BMP_CopyFromBitmap]; vt[BMP_CopyFromBitmap] = (void *)h_CopyFromBitmap;
    o_CopyFromRT     = (fn_CopyFromRT)vt[BMP_CopyFromRT];         vt[BMP_CopyFromRT]     = (void *)h_CopyFromRT;
    o_CopyFromMemory = (fn_CopyFromMemory)vt[BMP_CopyFromMemory]; vt[BMP_CopyFromMemory] = (void *)h_CopyFromMemory;
    VirtualProtect(vt, 16 * sizeof(void *), old, &old);
    g_hooked_bmp_vtbl = vt;
    logf("hooked bitmap vtable %p", vt);
}

// ---------------------------------------------------------------- readback of a real bitmap
static ImgP read_bitmap(void *bmp, bool *cacheable)
{
    hook_bitmap_vtbl(bmp);
    SizeU sz; ((fn_GetPixelSize)VT(bmp)[BMP_GetPixelSize])(bmp, &sz);
    PixFmt pf; ((fn_GetPixelFormat)VT(bmp)[BMP_GetPixelFormat])(bmp, &pf);
    float dx = 96, dy = 96; ((fn_GetDpi)VT(bmp)[BMP_GetDpi])(bmp, &dx, &dy);
    UINT32 opts = 0;
    void *b1 = nullptr;
    if (SUCCEEDED(QIP(bmp, IID_ID2D1Bitmap1_, &b1))) { opts = ((fn_GetOptions)VT(b1)[BMP_GetOptions])(b1); ReleaseP(b1); }
    if (opts & OPT_TARGET) *cacheable = false;         // GPU-drawn content: can change without us seeing it

    std::string key;
    if (*cacheable) {
        char k[64]; snprintf(k, sizeof k, "R%p:%u", bmp, g_gen[bmp]);
        key = k;
        auto it = g_cache.find(key);
        if (it != g_cache.end()) { it->second.last = ++g_tick; g_st.hits++; return it->second.img; }
    }

    auto img = std::make_shared<Img>();
    img->w = sz.w; img->h = sz.h; img->dpix = dx; img->dpiy = dy;
    img->px.assign((size_t)sz.w * sz.h, 0);
    if (!sz.w || !sz.h) return img;

    uint64_t t0 = now_us();
    void *stage = nullptr; MappedRect m{};
    if (opts & OPT_CPU_READ) {                         // already mappable
        stage = bmp; AddRefP(stage);
    } else {
        BmpProps1 p{pf, dx, dy, OPT_CPU_READ | OPT_CANNOT_DRAW, nullptr};
        HRESULT hr = ((fn_CreateBitmap1)VT(g_ctx)[CTX_CreateBitmap1])(g_ctx, sz, nullptr, 0, &p, &stage);
        if (FAILED(hr)) { logf("staging CreateBitmap %ux%u fmt %u/%u failed %#lx", sz.w, sz.h, pf.format, pf.alpha, hr); return img; }
        hr = o_CopyFromBitmap ? o_CopyFromBitmap(stage, nullptr, bmp, nullptr)
                              : ((fn_CopyFromBitmap)VT(stage)[BMP_CopyFromBitmap])(stage, nullptr, bmp, nullptr);
        if (FAILED(hr)) { logf("CopyFromBitmap failed %#lx", hr); ReleaseP(stage); return img; }
    }
    HRESULT hr = ((fn_Map)VT(stage)[BMP_Map])(stage, 1 /*READ*/, &m);
    if (FAILED(hr)) { logf("Map failed %#lx", hr); ReleaseP(stage); return img; }
    for (UINT32 y = 0; y < sz.h; y++) {
        const uint32_t *src = (const uint32_t *)(m.bits + (size_t)y * m.pitch);
        uint32_t *dst = &img->px[(size_t)y * sz.w];
        for (UINT32 x = 0; x < sz.w; x++) {
            uint32_t p = src[x];
            if (pf.format == DXGI_R8G8B8A8) p = (p & 0xff00ff00) | ((p >> 16) & 0xff) | ((p & 0xff) << 16);
            if (pf.alpha == ALPHA_IGNORE) p |= 0xff000000;
            else if (pf.alpha == ALPHA_STRAIGHT) { float c[4]; unpack(p, c); c[0] *= c[3]; c[1] *= c[3]; c[2] *= c[3]; p = pack(c); }
            dst[x] = p;
        }
    }
    ((fn_Unmap)VT(stage)[BMP_Unmap])(stage);
    ReleaseP(stage);
    g_st.readbacks++; g_st.rb_us += now_us() - t0;

    if (*cacheable) {
        AddRefP(bmp);                                  // keep the pointer from being reused
        CacheEntry e; e.img = img; e.held = bmp; e.last = ++g_tick;
        g_cache[key] = e; g_cache_bytes += img->px.size() * 4;
    }
    return img;
}

// ---------------------------------------------------------------- fake effect + output image
enum Kind { K_CHROMAKEY, K_COLORMATRIX, K_TINT, K_COMPOSITE, K_PREMULTIPLY };
static const char *kind_name[] = {"ChromaKey", "ColorMatrix", "Tint", "Composite", "Premultiply"};

struct FakeOutput;
struct FakeEffect;
static void gpu_release_effect(FakeEffect *e);
struct FakeEffect {
    void **vtbl; LONG ref; Kind kind;
    std::vector<void *> inputs;                        // ID2D1Image*, AddRef'd
    std::unordered_map<UINT32, std::vector<BYTE>> props;
    FakeOutput *output;                                // weak
};
struct FakeOutput { void **vtbl; LONG ref; FakeEffect *fx; };

static void **g_fx_vtbl, **g_out_vtbl;

static bool is_fake_output(void *img) { return img && VT(img) == g_out_vtbl; }

static float prop_f(FakeEffect *e, UINT32 i, int comp, float def)
{
    auto it = e->props.find(i);
    if (it == e->props.end() || it->second.size() < (size_t)(comp + 1) * 4) return def;
    float f; memcpy(&f, &it->second[comp * 4], 4); return f;
}
static UINT32 prop_u(FakeEffect *e, UINT32 i, UINT32 def)
{
    auto it = e->props.find(i);
    if (it == e->props.end() || it->second.empty()) return def;
    UINT32 v = 0; memcpy(&v, it->second.data(), std::min<size_t>(4, it->second.size())); return v;
}

static ImgP eval_image(void *img, std::string &key, bool *cacheable);

static ImgP eval_effect(FakeEffect *e, std::string &key, bool *cacheable)
{
    // build the key: kind, props, input keys
    std::vector<ImgP> in;
    key = "E"; key += (char)('0' + e->kind);
    for (UINT32 i = 0; i < 4; i++) {
        auto it = e->props.find(i);
        key += '|';
        if (it != e->props.end()) key.append((const char *)it->second.data(), it->second.size());
    }
    for (size_t i = 0; i < e->inputs.size(); i++) {
        std::string k;
        in.push_back(eval_image(e->inputs[i], k, cacheable));
        key += "[" + k + "]";
    }
    if (*cacheable) {
        auto it = g_cache.find(key);
        if (it != g_cache.end()) { it->second.last = ++g_tick; g_st.hits++; return it->second.img; }
    }

    uint64_t t0 = now_us();
    g_st.evals++;
    auto out = std::make_shared<Img>();
    ImgP a = in.size() > 0 && in[0] ? in[0] : std::make_shared<Img>();

    switch (e->kind) {
    case K_CHROMAKEY: {
        float kr = prop_f(e, 0, 0, 0), kg = prop_f(e, 0, 1, 0), kb = prop_f(e, 0, 2, 0);
        float tol = prop_f(e, 1, 0, 0.1f);
        bool inv = prop_u(e, 2, 0) != 0, feather = prop_u(e, 3, 0) != 0;
        *out = *a;
        for (auto &p : out->px) {
            float c[4]; unpack(p, c);
            if (c[3] <= 0) continue;
            float r = c[0] / c[3], g = c[1] / c[3], b = c[2] / c[3];
            float d = sqrtf((r - kr) * (r - kr) + (g - kg) * (g - kg) + (b - kb) * (b - kb));
            float keep;                                  // 0 = keyed out
            if (feather && tol > 0) keep = std::min(1.f, std::max(0.f, (d - tol) / tol));
            else keep = d <= tol ? 0.f : 1.f;
            if (inv) keep = 1.f - keep;
            if (keep >= 1.f) continue;
            for (int k = 0; k < 4; k++) c[k] *= keep;
            p = pack(c);
        }
        break;
    }
    case K_COLORMATRIX: {
        float m[5][4] = {{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,0,1},{0,0,0,0}};
        auto it = e->props.find(0);
        if (it != e->props.end() && it->second.size() >= sizeof m) memcpy(m, it->second.data(), sizeof m);
        bool straight = prop_u(e, 1, 1) == 2;
        *out = *a;
        for (auto &p : out->px) {
            float c[4]; unpack(p, c);
            if (!straight && c[3] > 0) { c[0] /= c[3]; c[1] /= c[3]; c[2] /= c[3]; }
            float o[4];
            for (int j = 0; j < 4; j++) o[j] = c[0] * m[0][j] + c[1] * m[1][j] + c[2] * m[2][j] + c[3] * m[3][j] + m[4][j];
            for (int j = 0; j < 4; j++) o[j] = o[j] < 0 ? 0 : o[j] > 1 ? 1 : o[j];
            if (!straight) { o[0] *= o[3]; o[1] *= o[3]; o[2] *= o[3]; }
            p = pack(o);
        }
        break;
    }
    case K_TINT: {
        float t[4] = {prop_f(e, 0, 0, 1), prop_f(e, 0, 1, 1), prop_f(e, 0, 2, 1), prop_f(e, 0, 3, 1)};
        *out = *a;
        for (auto &p : out->px) {
            float c[4]; unpack(p, c);
            c[0] *= t[0] * t[3]; c[1] *= t[1] * t[3]; c[2] *= t[2] * t[3]; c[3] *= t[3];
            p = pack(c);
        }
        break;
    }
    case K_PREMULTIPLY: {
        *out = *a;
        for (auto &p : out->px) {
            float c[4]; unpack(p, c);
            // input is straight; unpack gives straight values here
            uint32_t A = p >> 24;
            if (A == 255) continue;
            c[0] *= c[3]; c[1] *= c[3]; c[2] *= c[3];
            p = pack(c);
        }
        break;
    }
    case K_COMPOSITE: {
        UINT32 mode = prop_u(e, 0, 0);
        ImgP d = a, s = in.size() > 1 && in[1] ? in[1] : std::make_shared<Img>();
        out->w = std::max(d->w, s->w); out->h = std::max(d->h, s->h);
        out->dpix = d->w ? d->dpix : s->dpix; out->dpiy = d->w ? d->dpiy : s->dpiy;
        out->px.assign((size_t)out->w * out->h, 0);
        for (UINT32 y = 0; y < out->h; y++)
            for (UINT32 x = 0; x < out->w; x++) {
                float dc[4] = {0,0,0,0}, sc[4] = {0,0,0,0};
                bool din = x < d->w && y < d->h, sin = x < s->w && y < s->h;
                if (din) unpack(d->px[(size_t)y * d->w + x], dc);
                if (sin) unpack(s->px[(size_t)y * s->w + x], sc);
                float o[4], sa = sc[3], da = dc[3];
                for (int k = 0; k < 4; k++) {
                    float S = sc[k], D = dc[k];
                    switch (mode) {
                    default:
                    case 0:  o[k] = S + D * (1 - sa); break;              // source over
                    case 1:  o[k] = D + S * (1 - da); break;              // destination over
                    case 2:  o[k] = S * da; break;                        // source in
                    case 3:  o[k] = D * sa; break;                        // destination in
                    case 4:  o[k] = S * (1 - da); break;                  // source out
                    case 5:  o[k] = D * (1 - sa); break;                  // destination out
                    case 6:  o[k] = S * da + D * (1 - sa); break;         // source atop
                    case 7:  o[k] = D * sa + S * (1 - da); break;         // destination atop
                    case 8:  o[k] = S * (1 - da) + D * (1 - sa); break;   // xor
                    case 9:  o[k] = std::min(1.f, S + D); break;          // plus
                    case 10: o[k] = S; break;                             // source copy
                    case 11: o[k] = sin ? S : D; break;                   // bounded source copy
                    case 12: o[k] = k == 3 ? D : (da - D) * sa + D * (1 - sa); break; // mask invert
                    }
                }
                out->px[(size_t)y * out->w + x] = pack(o);
            }
        break;
    }
    }
    g_st.ev_us += now_us() - t0;
    if (g_verbose) logf("eval %s %ux%u cacheable=%d", kind_name[e->kind], out->w, out->h, *cacheable);

    if (*cacheable) {
        CacheEntry ce; ce.img = out; ce.last = ++g_tick;
        g_cache[key] = ce; g_cache_bytes += out->px.size() * 4;
        cache_trim();
    }
    return out;
}

static ImgP eval_image(void *img, std::string &key, bool *cacheable)
{
    if (!img) { key = "0"; return std::make_shared<Img>(); }
    if (is_fake_output(img)) return eval_effect(((FakeOutput *)img)->fx, key, cacheable);
    void *bmp = nullptr;
    if (SUCCEEDED(QIP(img, IID_ID2D1Bitmap_, &bmp))) {
        bool c = true;
        ImgP r = read_bitmap(bmp, &c);
        char k[64]; snprintf(k, sizeof k, "R%p:%u", bmp, g_gen[bmp]);
        if (!c) { *cacheable = false; snprintf(k, sizeof k, "U%u", ++g_uncached_counter); }
        key = k;
        ReleaseP(bmp);
        return r;
    }
    static bool warned; if (!warned) { warned = true; logf("effect input %p is neither a bitmap nor a fake effect output", img); }
    *cacheable = false; key = "?"; return std::make_shared<Img>();
}

// ---------------------------------------------------------------- GPU path (D3D11 pixel shader)
static const char g_hlsl[] = R"(
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
cbuffer cb : register(b0) { float4 m0; float4 m1; float4 m2; float4 m3; float4 m4; float4 col; float4 prm; int4 mode; float4 sizes; };
float4 ld0(int2 p) { return (p.x < (int)sizes.x && p.y < (int)sizes.y) ? t0.Load(int3(p, 0)) : float4(0, 0, 0, 0); }
float4 ld1(int2 p) { return (p.x < (int)sizes.z && p.y < (int)sizes.w) ? t1.Load(int3(p, 0)) : float4(0, 0, 0, 0); }
float4 vsmain(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy);
    float4 a = ld0(p);
    int k = mode.x;
    if (k == 0) {
        float3 c = a.a > 0 ? a.rgb / a.a : float3(0, 0, 0);
        float d = distance(c, col.rgb);
        float keep = d <= prm.x ? 0.0 : 1.0;
        if (prm.z > 0.5 && prm.x > 0) keep = saturate((d - prm.x) / prm.x);
        if (a.a <= 0) keep = 1.0;
        if (prm.y > 0.5) keep = 1.0 - keep;
        return a * keep;
    }
    if (k == 1) {
        float4 c = a;
        if (prm.w < 0.5 && c.a > 0) c.rgb = c.rgb / c.a;
        float4 o = saturate(c.r * m0 + c.g * m1 + c.b * m2 + c.a * m3 + m4);
        if (prm.w < 0.5) o.rgb = o.rgb * o.a;
        return o;
    }
    if (k == 2) return float4(a.rgb * col.rgb * col.a, a.a * col.a);
    if (k == 4) return float4(a.rgb * a.a, a.a);
    float4 s = ld1(p);
    float4 d = a;
    float sa = s.a, da = d.a;
    int cm = mode.y;
    if (cm == 1) return d + s * (1 - da);
    if (cm == 2) return s * da;
    if (cm == 3) return d * sa;
    if (cm == 4) return s * (1 - da);
    if (cm == 5) return d * (1 - sa);
    if (cm == 6) return s * da + d * (1 - sa);
    if (cm == 7) return d * sa + s * (1 - da);
    if (cm == 8) return s * (1 - da) + d * (1 - sa);
    if (cm == 9) return min(s + d, float4(1, 1, 1, 1));
    if (cm == 10) return s;
    if (cm == 11) return (p.x < (int)sizes.z && p.y < (int)sizes.w) ? s : d;
    return s + d * (1 - sa);
}
)";

struct CBData { float m[5][4]; float col[4]; float prm[4]; int mode[4]; float sizes[4]; };

static ID3D11Device1 *g_dev;
static ID3D11DeviceContext1 *g_imm;
static ID3DDeviceContextState *g_state;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11Buffer *g_cb;
static bool g_gpu_failed;

typedef HRESULT(WINAPI *fn_D3DCompile)(const void *, SIZE_T, const char *, const void *, void *, const char *,
                                       const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);

static ID3D11Texture2D *bitmap_tex(void *bmp1)
{
    void *surf = nullptr;
    typedef HRESULT(__stdcall *fn_GetSurface)(void *, void **);
    if (FAILED(((fn_GetSurface)VT(bmp1)[13])(bmp1, &surf)) || !surf) return nullptr;
    ID3D11Texture2D *t = nullptr;
    QIP(surf, __uuidof(ID3D11Texture2D), (void **)&t);
    ReleaseP(surf);
    return t;
}

static bool gpu_init(ID3D11Texture2D *tex)
{
    ID3D11Device *d0 = nullptr;
    tex->GetDevice(&d0);
    if (!d0) return false;
    HRESULT hr = d0->QueryInterface(__uuidof(ID3D11Device1), (void **)&g_dev);
    d0->Release();
    if (FAILED(hr)) { logf("gpu: no ID3D11Device1 (%#lx)", hr); return false; }
    g_dev->GetImmediateContext1(&g_imm);
    D3D_FEATURE_LEVEL fl = g_dev->GetFeatureLevel();
    hr = g_dev->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &g_state);
    if (FAILED(hr)) { logf("gpu: CreateDeviceContextState failed %#lx", hr); return false; }

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    fn_D3DCompile comp = dc ? (fn_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!comp) { logf("gpu: no D3DCompile"); return false; }
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    hr = comp(g_hlsl, sizeof g_hlsl - 1, "fairyfix", nullptr, nullptr, "vsmain", "vs_4_0", 0, 0, &vs, &err);
    if (FAILED(hr)) { logf("gpu: VS compile failed %#lx %s", hr, err ? (char *)err->GetBufferPointer() : ""); return false; }
    hr = comp(g_hlsl, sizeof g_hlsl - 1, "fairyfix", nullptr, nullptr, "psmain", "ps_4_0", 0, 0, &ps, &err);
    if (FAILED(hr)) { logf("gpu: PS compile failed %#lx %s", hr, err ? (char *)err->GetBufferPointer() : ""); return false; }
    hr = g_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) hr = g_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_ps);
    vs->Release(); ps->Release();
    if (FAILED(hr)) { logf("gpu: shader create failed %#lx", hr); return false; }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(CBData); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = g_dev->CreateBuffer(&bd, nullptr, &g_cb);
    if (FAILED(hr)) { logf("gpu: cbuffer failed %#lx", hr); return false; }
    logf("gpu: initialised (feature level %#x)", fl);
    return true;
}

// per-effect GPU output (kept on the effect; see FakeEffect::gpu_out)
struct GpuOut { void *bmp = nullptr; ID3D11RenderTargetView *rtv = nullptr; UINT32 w = 0, h = 0; };
static std::unordered_map<FakeEffect *, GpuOut> g_gpu_out;
static void gpu_release_effect(FakeEffect *e)
{
    auto g = g_gpu_out.find(e);
    if (g == g_gpu_out.end()) return;
    if (g->second.rtv) g->second.rtv->Release();
    if (g->second.bmp) ReleaseP(g->second.bmp);
    g_gpu_out.erase(g);
}

// Evaluate an effect on the GPU. Returns the effect-owned output bitmap (no new reference).
static void *eval_gpu(FakeEffect *e, int depth)
{
    if (depth > 8) return nullptr;
    void *b1[2] = {nullptr, nullptr};
    ID3D11ShaderResourceView *srv[2] = {nullptr, nullptr};
    SizeU sz[2] = {{0, 0}, {0, 0}};
    float dpix = 96, dpiy = 96;
    bool ok = true;
    size_t n = std::min<size_t>(2, e->inputs.size());
    for (size_t i = 0; i < n && ok; i++) {
        void *img = e->inputs[i];
        if (!img) continue;
        if (is_fake_output(img)) {
            b1[i] = eval_gpu(((FakeOutput *)img)->fx, depth + 1);
            if (!b1[i]) { ok = false; break; }
            AddRefP(b1[i]);
        } else if (FAILED(QIP(img, IID_ID2D1Bitmap1_, &b1[i]))) { ok = false; break; }
        ((fn_GetPixelSize)VT(b1[i])[BMP_GetPixelSize])(b1[i], &sz[i]);
        if (i == 0) ((fn_GetDpi)VT(b1[i])[BMP_GetDpi])(b1[i], &dpix, &dpiy);
        ID3D11Texture2D *tex = bitmap_tex(b1[i]);
        if (!tex) { ok = false; break; }
        if (!g_dev && !g_gpu_failed) { if (!gpu_init(tex)) g_gpu_failed = true; }
        if (g_gpu_failed) { tex->Release(); ok = false; break; }
        HRESULT hr = g_dev->CreateShaderResourceView(tex, nullptr, &srv[i]);
        tex->Release();
        if (FAILED(hr)) { static int w; if (w++ < 5) logf("gpu: input SRV failed %#lx", hr); ok = false; }
    }
    void *result = nullptr;
    if (ok && (g_dev || !g_gpu_failed)) {
        if (!g_dev) {                                    // effect with no inputs before init: can't init yet
            ok = false;
        }
    }
    if (ok && g_dev) {
        UINT32 w = sz[0].w, h = sz[0].h;
        if (e->kind == K_COMPOSITE) { w = std::max(w, sz[1].w); h = std::max(h, sz[1].h); }
        w = std::max<UINT32>(w, 1); h = std::max<UINT32>(h, 1);
        GpuOut &go = g_gpu_out[e];
        if (!go.bmp || go.w != w || go.h != h) {
            if (go.rtv) go.rtv->Release();
            if (go.bmp) ReleaseP(go.bmp);
            go = GpuOut();
            BmpProps1 p{{DXGI_B8G8R8A8, ALPHA_PREMUL}, dpix, dpiy, OPT_TARGET, nullptr};
            HRESULT hr = ((fn_CreateBitmap1)VT(g_ctx)[CTX_CreateBitmap1])(g_ctx, SizeU{w, h}, nullptr, 0, &p, &go.bmp);
            ID3D11Texture2D *tex = SUCCEEDED(hr) ? bitmap_tex(go.bmp) : nullptr;
            if (tex) { hr = g_dev->CreateRenderTargetView(tex, nullptr, &go.rtv); tex->Release(); }
            if (!tex || FAILED(hr) || !go.rtv) {
                logf("gpu: output %ux%u failed %#lx", w, h, hr);
                if (go.bmp) ReleaseP(go.bmp);
                go = GpuOut(); ok = false;
            } else { go.w = w; go.h = h; }
        }
        if (ok) {
            CBData cb{};
            float ident[5][4] = {{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,0,1},{0,0,0,0}};
            memcpy(cb.m, ident, sizeof ident);
            auto it = e->props.find(0);
            switch (e->kind) {
            case K_CHROMAKEY:
                cb.col[0] = prop_f(e, 0, 0, 0); cb.col[1] = prop_f(e, 0, 1, 0); cb.col[2] = prop_f(e, 0, 2, 0);
                cb.prm[0] = prop_f(e, 1, 0, 0.1f); cb.prm[1] = prop_u(e, 2, 0) ? 1.f : 0.f; cb.prm[2] = prop_u(e, 3, 0) ? 1.f : 0.f;
                break;
            case K_COLORMATRIX:
                if (it != e->props.end() && it->second.size() >= sizeof cb.m) memcpy(cb.m, it->second.data(), sizeof cb.m);
                cb.prm[3] = prop_u(e, 1, 1) == 2 ? 1.f : 0.f;
                break;
            case K_TINT:
                for (int k = 0; k < 4; k++) cb.col[k] = prop_f(e, 0, k, 1);
                break;
            case K_COMPOSITE: cb.mode[1] = (int)prop_u(e, 0, 0); break;
            default: break;
            }
            cb.mode[0] = e->kind;
            cb.sizes[0] = (float)sz[0].w; cb.sizes[1] = (float)sz[0].h; cb.sizes[2] = (float)sz[1].w; cb.sizes[3] = (float)sz[1].h;

            ID3DDeviceContextState *prev = nullptr;
            g_imm->SwapDeviceContextState(g_state, &prev);
            D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
            g_imm->RSSetViewports(1, &vp);
            g_imm->OMSetRenderTargets(1, &go.rtv, nullptr);
            g_imm->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            g_imm->IASetInputLayout(nullptr);
            g_imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_imm->VSSetShader(g_vs, nullptr, 0);
            g_imm->PSSetShader(g_ps, nullptr, 0);
            g_imm->UpdateSubresource(g_cb, 0, nullptr, &cb, 0, 0);
            g_imm->PSSetConstantBuffers(0, 1, &g_cb);
            g_imm->PSSetShaderResources(0, 2, srv);
            g_imm->Draw(3, 0);
            ID3D11ShaderResourceView *nulls[2] = {nullptr, nullptr};
            g_imm->PSSetShaderResources(0, 2, nulls);
            g_imm->OMSetRenderTargets(0, nullptr, nullptr);
            g_imm->SwapDeviceContextState(prev, nullptr);
            if (prev) prev->Release();
            g_gpu_passes++;
            result = go.bmp;
            if (g_verbose) logf("gpu %s %ux%u", kind_name[e->kind], w, h);
        }
    }
    for (int i = 0; i < 2; i++) { if (srv[i]) srv[i]->Release(); if (b1[i]) ReleaseP(b1[i]); }
    return result;
}

// resolve a fake output into a real Wine bitmap (new reference)
static HRESULT output_to_bitmap(FakeOutput *o, void **out)
{
    stats_maybe();
    if (!g_gpu_failed) {
        void *b = eval_gpu(o->fx, 0);
        if (b) { AddRefP(b); *out = b; return S_OK; }
        static int warned; if (warned++ < 3) logf("gpu path failed for %s, using CPU path", kind_name[o->fx->kind]);
    }
    std::string key; bool cacheable = true;
    ImgP img = eval_effect(o->fx, key, &cacheable);
    CacheEntry *ce = nullptr;
    if (cacheable) {
        auto it = g_cache.find(key);
        if (it != g_cache.end()) { ce = &it->second; if (ce->gpu) { AddRefP(ce->gpu); *out = ce->gpu; return S_OK; } }
    }
    SizeU sz{std::max<UINT32>(img->w, 1), std::max<UINT32>(img->h, 1)};
    static const uint32_t zero = 0;
    BmpProps1 p{{DXGI_B8G8R8A8, ALPHA_PREMUL}, img->dpix, img->dpiy, 0, nullptr};
    void *bmp = nullptr;
    HRESULT hr = ((fn_CreateBitmap1)VT(g_ctx)[CTX_CreateBitmap1])(g_ctx, sz, img->w ? (const void *)img->px.data() : &zero,
                                                                  img->w ? img->w * 4 : 4, &p, &bmp);
    if (FAILED(hr)) { logf("upload CreateBitmap %ux%u failed %#lx", sz.w, sz.h, hr); return hr; }
    g_st.uploads++;
    if (ce) { ce->gpu = bmp; AddRefP(bmp); }
    *out = bmp;
    return S_OK;
}

// ---- FakeOutput (ID2D1Image) methods
static HRESULT __stdcall out_QI(FakeOutput *o, const GUID *iid, void **out)
{
    if (IsEqualGUID(*iid, IID_ID2D1Bitmap_) || IsEqualGUID(*iid, IID_ID2D1Bitmap1_)) {
        void *bmp = nullptr;
        HRESULT hr = output_to_bitmap(o, &bmp);
        if (FAILED(hr)) { *out = nullptr; return E_NOINTERFACE; }
        if (IsEqualGUID(*iid, IID_ID2D1Bitmap1_)) { HRESULT h2 = QIP(bmp, *iid, out); ReleaseP(bmp); return h2; }
        *out = bmp; return S_OK;
    }
    if (IsEqualGUID(*iid, IID_ID2D1Image_) || IsEqualGUID(*iid, IID_ID2D1Resource_) || IsEqualGUID(*iid, IID_IUnknown_)) {
        InterlockedIncrement(&o->ref); *out = o; return S_OK;
    }
    if (g_verbose) logf("output QI for unknown iid %08lx", iid->Data1);
    *out = nullptr; return E_NOINTERFACE;
}
static ULONG __stdcall out_AddRef(FakeOutput *o) { return InterlockedIncrement(&o->ref); }
static ULONG __stdcall out_Release(FakeOutput *o)
{
    LONG r = InterlockedDecrement(&o->ref);
    if (!r) { if (o->fx->output == o) o->fx->output = nullptr; ReleaseP(o->fx); delete o; }
    return r;
}
static void __stdcall out_GetFactory(FakeOutput *, void **f) { ((fn_GetFactory)VT(g_ctx)[CTX_GetFactory])(g_ctx, f); }

// ---- FakeEffect (ID2D1Effect) methods
static HRESULT __stdcall fx_QI(FakeEffect *e, const GUID *iid, void **out)
{
    if (IsEqualGUID(*iid, IID_IUnknown_)) { InterlockedIncrement(&e->ref); *out = e; return S_OK; }
    // ID2D1Effect / ID2D1Properties
    static const GUID IID_Eff = {0x28211a43,0x7d89,0x476f,{0x81,0x81,0x2d,0x61,0x59,0xb2,0x20,0xad}};
    static const GUID IID_Props = {0x483473d7,0xcd46,0x4f9d,{0x9d,0x3a,0x31,0x12,0xaa,0x80,0x15,0x9d}};
    if (IsEqualGUID(*iid, IID_Eff) || IsEqualGUID(*iid, IID_Props)) { InterlockedIncrement(&e->ref); *out = e; return S_OK; }
    *out = nullptr; return E_NOINTERFACE;
}
static ULONG __stdcall fx_AddRef(FakeEffect *e) { return InterlockedIncrement(&e->ref); }
static ULONG __stdcall fx_Release(FakeEffect *e)
{
    LONG r = InterlockedDecrement(&e->ref);
    if (!r) { for (void *i : e->inputs) if (i) ReleaseP(i); gpu_release_effect(e); delete e; }
    return r;
}
static UINT32  __stdcall fx_GetPropertyCount(FakeEffect *) { return 4; }
static HRESULT __stdcall fx_GetPropertyName(FakeEffect *, UINT32, WCHAR *n, UINT32 c) { if (c) n[0] = 0; return E_NOTIMPL; }
static UINT32  __stdcall fx_GetPropertyNameLength(FakeEffect *, UINT32) { return 0; }
static UINT32  __stdcall fx_GetType(FakeEffect *, UINT32) { return 0; }
static UINT32  __stdcall fx_GetPropertyIndex(FakeEffect *, const WCHAR *) { return 0xffffffff; }
static HRESULT __stdcall fx_SetValueByName(FakeEffect *, const WCHAR *, UINT32, const BYTE *, UINT32) { return E_NOTIMPL; }
static HRESULT __stdcall fx_SetValue(FakeEffect *e, UINT32 idx, UINT32 type, const BYTE *data, UINT32 size)
{
    if (!data) return E_INVALIDARG;
    e->props[idx].assign(data, data + size);
    if (g_verbose) logf("%s SetValue(%u, type %u, %u bytes)", kind_name[e->kind], idx, type, size);
    return S_OK;
}
static HRESULT __stdcall fx_GetValueByName(FakeEffect *, const WCHAR *, UINT32, BYTE *, UINT32) { return E_NOTIMPL; }
static HRESULT __stdcall fx_GetValue(FakeEffect *e, UINT32 idx, UINT32, BYTE *data, UINT32 size)
{
    auto it = e->props.find(idx);
    if (it == e->props.end()) { memset(data, 0, size); return S_OK; }
    memset(data, 0, size); memcpy(data, it->second.data(), std::min<size_t>(size, it->second.size())); return S_OK;
}
static UINT32  __stdcall fx_GetValueSize(FakeEffect *e, UINT32 idx) { auto it = e->props.find(idx); return it == e->props.end() ? 0 : (UINT32)it->second.size(); }
static HRESULT __stdcall fx_GetSubProperties(FakeEffect *, UINT32, void **o) { *o = nullptr; return E_NOTIMPL; }
static void    __stdcall fx_SetInput(FakeEffect *e, UINT32 idx, void *img, BOOL)
{
    if (idx >= 8) return;
    if (e->inputs.size() <= idx) e->inputs.resize(idx + 1, nullptr);
    if (img) AddRefP(img);
    if (e->inputs[idx]) ReleaseP(e->inputs[idx]);
    e->inputs[idx] = img;
}
static HRESULT __stdcall fx_SetInputCount(FakeEffect *e, UINT32 n)
{
    while (e->inputs.size() > n) { if (e->inputs.back()) ReleaseP(e->inputs.back()); e->inputs.pop_back(); }
    e->inputs.resize(n, nullptr); return S_OK;
}
static void    __stdcall fx_GetInput(FakeEffect *e, UINT32 idx, void **img)
{
    *img = idx < e->inputs.size() ? e->inputs[idx] : nullptr;
    if (*img) AddRefP(*img);
}
static UINT32  __stdcall fx_GetInputCount(FakeEffect *e) { return (UINT32)e->inputs.size(); }
static void    __stdcall fx_GetOutput(FakeEffect *e, void **out)
{
    if (!e->output) {
        auto *o = new FakeOutput{g_out_vtbl, 0, e};
        AddRefP(e);
        e->output = o;
    }
    out_AddRef(e->output);
    *out = e->output;
}

static void *fx_vtbl_arr[] = {
    (void *)fx_QI, (void *)fx_AddRef, (void *)fx_Release,
    (void *)fx_GetPropertyCount, (void *)fx_GetPropertyName, (void *)fx_GetPropertyNameLength, (void *)fx_GetType,
    (void *)fx_GetPropertyIndex, (void *)fx_SetValueByName, (void *)fx_SetValue, (void *)fx_GetValueByName,
    (void *)fx_GetValue, (void *)fx_GetValueSize, (void *)fx_GetSubProperties,
    (void *)fx_SetInput, (void *)fx_SetInputCount, (void *)fx_GetInput, (void *)fx_GetInputCount, (void *)fx_GetOutput,
};
static void *out_vtbl_arr[] = { (void *)out_QI, (void *)out_AddRef, (void *)out_Release, (void *)out_GetFactory };

// ---------------------------------------------------------------- CreateEffect hook (called from patched game code)
static HRESULT __stdcall hook_CreateEffect(void *ctx, const GUID *clsid, void **out)
{
    int kind = -1;
    if (IsEqualGUID(*clsid, CLSID_ChromaKey)) kind = K_CHROMAKEY;
    else if (IsEqualGUID(*clsid, CLSID_ColorMatrix)) kind = K_COLORMATRIX;
    else if (IsEqualGUID(*clsid, CLSID_Tint)) kind = K_TINT;
    else if (IsEqualGUID(*clsid, CLSID_Composite)) kind = K_COMPOSITE;
    else if (IsEqualGUID(*clsid, CLSID_Premultiply)) kind = K_PREMULTIPLY;
    if (kind < 0) {
        logf("CreateEffect %08lx passed through to Wine", clsid->Data1);
        return ((fn_CreateEffect)VT(ctx)[CTX_CreateEffect])(ctx, clsid, out);
    }
    if (!g_ctx) { g_ctx = ctx; AddRefP(ctx); }
    auto *e = new FakeEffect{g_fx_vtbl, 1, (Kind)kind, {}, {}, nullptr};
    if (kind == K_COMPOSITE) e->inputs.resize(2, nullptr); else e->inputs.resize(1, nullptr);
    *out = e;
    logf("CreateEffect %s -> stand-in %p (ctx %p)", kind_name[kind], e, ctx);
    return S_OK;
}

// ---------------------------------------------------------------- patch the game
// Finds every "push <clsid>; ...; call [reg+0xFC]" (ID2D1DeviceContext::CreateEffect) whose
// pushed CLSID is one of the five effects, so no fixed addresses are needed across updates.
static bool is_our_clsid(const BYTE *img_base, size_t img_size, uint32_t va)
{
    const BYTE *q = (const BYTE *)(uintptr_t)va;
    if (q < img_base || q + 16 > img_base + img_size) return false;
    const GUID *g = (const GUID *)q;
    return IsEqualGUID(*g, CLSID_ChromaKey) || IsEqualGUID(*g, CLSID_ColorMatrix) || IsEqualGUID(*g, CLSID_Tint)
        || IsEqualGUID(*g, CLSID_Composite) || IsEqualGUID(*g, CLSID_Premultiply);
}

static void install()
{
    BYTE *base = (BYTE *)GetModuleHandleW(nullptr);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    size_t img_size = nt->OptionalHeader.SizeOfImage;
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    int found = 0;
    for (int si = 0; si < nt->FileHeader.NumberOfSections; si++) {
        if (!(sec[si].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        BYTE *s = base + sec[si].VirtualAddress;
        size_t n = sec[si].Misc.VirtualSize;
        for (size_t i = 24; i + 6 <= n; i++) {
            // FF 90..97 (not 94: SIB) FC 00 00 00 = call dword ptr [reg+0xFC]
            if (s[i] != 0xFF || (s[i + 1] & 0xF8) != 0x90 || s[i + 1] == 0x94) continue;
            if (*(uint32_t *)(s + i + 2) != 0xFC) continue;
            bool match = false;
            for (size_t b = 5; b <= 24 && !match; b++)
                if (s[i - b] == 0x68 && is_our_clsid(base, img_size, *(uint32_t *)(s + i - b + 1))) match = true;
            if (!match) continue;
            BYTE *p = s + i;
            DWORD old;
            VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old);
            p[0] = 0xE8;
            *(int32_t *)(p + 1) = (int32_t)((BYTE *)hook_CreateEffect - (p + 5));
            p[5] = 0x90;
            VirtualProtect(p, 6, old, &old);
            FlushInstructionCache(GetCurrentProcess(), p, 6);
            logf("patched CreateEffect call at exe+%#x", (unsigned)(p - base));
            found++;
            i += 5;
        }
    }
    if (!found) logf("no CreateEffect call sites found: this game build is not supported, nothing patched");
    else logf("patched %d CreateEffect call sites (exe base %p)", found, base);
}

// ---------------------------------------------------------------- dinput forwarding
static HMODULE g_real;
static FARPROC realproc(const char *name)
{
    if (!g_real) {
        WCHAR path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat(path, L"\\dinput.dll");
        g_real = LoadLibraryW(path);
        if (!g_real) logf("could not load system dinput.dll (%lu)", GetLastError());
    }
    return g_real ? GetProcAddress(g_real, name) : nullptr;
}
extern "C" {
__declspec(dllexport) HRESULT __stdcall DirectInputCreateA(HINSTANCE h, DWORD v, void **o, void *u)
{ auto f = (HRESULT(__stdcall *)(HINSTANCE, DWORD, void **, void *))realproc("DirectInputCreateA"); return f ? f(h, v, o, u) : E_FAIL; }
__declspec(dllexport) HRESULT __stdcall DirectInputCreateW(HINSTANCE h, DWORD v, void **o, void *u)
{ auto f = (HRESULT(__stdcall *)(HINSTANCE, DWORD, void **, void *))realproc("DirectInputCreateW"); return f ? f(h, v, o, u) : E_FAIL; }
__declspec(dllexport) HRESULT __stdcall DirectInputCreateEx(HINSTANCE h, DWORD v, REFIID r, void **o, void *u)
{ auto f = (HRESULT(__stdcall *)(HINSTANCE, DWORD, REFIID, void **, void *))realproc("DirectInputCreateEx"); return f ? f(h, v, r, o, u) : E_FAIL; }
__declspec(dllexport) HRESULT __stdcall DllCanUnloadNow(void) { return S_FALSE; }
__declspec(dllexport) HRESULT __stdcall DllGetClassObject(REFCLSID c, REFIID r, void **o)
{ auto f = (HRESULT(__stdcall *)(REFCLSID, REFIID, void **))realproc("DllGetClassObject"); return f ? f(c, r, o) : E_FAIL; }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        g_fx_vtbl = fx_vtbl_arr; g_out_vtbl = out_vtbl_arr;
        char path[MAX_PATH]; GetModuleFileNameA(inst, path, MAX_PATH);
        char *slash = strrchr(path, '\\'); if (slash) strcpy(slash + 1, "fairyfix.log");
        g_log = fopen(path, "w");
        char v[8]; g_verbose = GetEnvironmentVariableA("FAIRYFIX_VERBOSE", v, sizeof v) > 0;
        char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        logf("fairyfix loaded into %s", exe);
        for (char *c = exe; *c; c++) *c = (char)tolower((unsigned char)*c);
        if (strstr(exe, "fairyland")) install();
        else logf("not the Fairyland executable, doing nothing");
    }
    return TRUE;
}
