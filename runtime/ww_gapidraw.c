#define _GNU_SOURCE
#include "ww_runtime.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

#ifdef WW_HAVE_LIBJPEG
#include <jpeglib.h>
#include <setjmp.h>
typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
} WWJpegErr;
static void ww_jpeg_err_exit(j_common_ptr cinfo) {
    WWJpegErr* e = (WWJpegErr*)cinfo->err;
    longjmp(e->jb, 1);
}
static uint32_t* decode_jpeg_libjpeg(const uint8_t* data, size_t sz, int* out_w, int* out_h) {
    struct jpeg_decompress_struct cinfo;
    WWJpegErr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = ww_jpeg_err_exit;
    uint32_t* pixels = NULL;
    uint8_t* row = NULL;
    if (setjmp(jerr.jb)) {
        free(row);
        free(pixels);
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, (const unsigned char*)data, (unsigned long)sz);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    int w = (int)cinfo.output_width, h = (int)cinfo.output_height;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) longjmp(jerr.jb, 1);
    pixels = (uint32_t*)malloc((size_t)w * (size_t)h * 4u);
    row = (uint8_t*)malloc((size_t)w * 3u);
    if (!pixels || !row) longjmp(jerr.jb, 1);
    while ((int)cinfo.output_scanline < h) {
        int y = (int)cinfo.output_scanline;
        JSAMPROW rp[1] = { row };
        jpeg_read_scanlines(&cinfo, rp, 1);
        uint32_t* dst = pixels + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            dst[x] = (uint32_t)row[x * 3] | ((uint32_t)row[x * 3 + 1] << 8) |
                     ((uint32_t)row[x * 3 + 2] << 16) | 0xFF000000u;
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(row);
    *out_w = w;
    *out_h = h;
    return pixels;
}
#endif

// GapiDraw 2.04 (gd204.dll) 41-method MSVC __thiscall shim for Westward.
// Performance-first architecture:
//   - All CGapiSurface objects stored in host-side 16-byte-aligned RGBA8888 buffers
//     keyed by guest `this` VA (never clobbering adjacent guest CWestwardApp fields!).
//   - ARM64 NEON fast paths for BltFast (colorkey/opacity), AlphaBltFast (separate
//     grayscale alpha-mask surface), and FillRect.
//   - `dirty` flag + `gl_tex` slot reserved on every surface for optional hybrid GLES2 batching.
//   - CGapiDisplay::Flip() / CGapiTimer::WaitForNextFrame() pump messages cooperatively
//     on the single game thread (0 mutex overhead, locked 60 FPS VSync pacing).

#define WW_MAX_SURFACES 16384
#define WW_SURF_MASK    (WW_MAX_SURFACES - 1)
#define GD_OK           0x00000000u
#define GD_WAIT         0x486600F0u
#define GDERR_GENERIC   0x80004005u

// GapiDraw 2.04 BltFast flags (verified directly from Westward sub_3f1d000 & sub_4c3360)
#define GDBLTFAST_KEYSRC          0x00000001u
#define GDBLTFAST_COLORFILL       0x00000002u
#define GDBLTFAST_OPACITY         0x00000004u
#define GDBLTFAST_COLORIZE        0x00000008u
#define GDBLTFAST_MIRRORLEFTRIGHT 0x00000010u
#define GDBLTFAST_MIRRORUPDOWN    0x00000020u

// GapiDraw 2.04 AlphaBltFast flags (verified directly from Westward sub_3f1d000)
#define GDALPHABLTFAST_OPACITY         0x00000001u
#define GDALPHABLTFAST_COLORIZE        0x00000004u
#define GDALPHABLTFAST_MIRRORLEFTRIGHT 0x00000010u
#define GDALPHABLTFAST_MIRRORUPDOWN    0x00000020u

// GapiDraw 2.04 Blt flags (verified directly from Westward sub_49d0b0)
#define GDBLT_MIRRORLEFTRIGHT 0x00000002u
#define GDBLT_MIRRORUPDOWN    0x00000004u
#define GDBLT_KEYSRC          0x00000100u
#define GDBLT_ROTATIONANGLE   0x00000400u
#define GDBLT_OPACITY         0x00000800u

// GapiDraw 2.04 FillRect & DrawLine/DrawRect flags
#define GDFILLRECT_OPACITY    0x00000002u
#define GDLINE_OPACITY        0x00000001u

typedef struct {
    uint8_t slot_state;    // 0 = empty, 1 = live, 2 = tombstone
    uint32_t guest_va;
    int width;
    int height;
    uint32_t* pixels;      // 16-byte-aligned RGBA8888 (R=low byte, G, B, A=high byte)
    bool owns_pixels;      // false for backbuffer alias returned by GetBackBuffer
    bool has_colorkey;
    uint32_t colorkey_rgb; // 0x00BBGGRR (matches RGBA8888 low 24 bits!)
    bool has_clip;
    int clip_l, clip_t, clip_r, clip_b;
    uint32_t active_dc;
    // Reserved for optional Hybrid GLES2 Sprite Batcher upgrade:
    bool dirty;
    uint32_t gl_tex;
} WWGapiSurface;

typedef struct {
    WWGapiSurface surfaces[WW_MAX_SURFACES];
    uint32_t display_va;
    int disp_w, disp_h;
    uint32_t* backbuf; // WW_SCREEN_W * WW_SCREEN_H RGBA8888
    uint32_t target_fps;
    uint64_t last_frame_us;
    bool input_open;
} WWGapiState;

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_thiscall(CpuContext* c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

static uint32_t* alloc_aligned_pixels(int w, int h) {
    size_t bytes = (size_t)w * (size_t)h * 4u;
    if (bytes == 0) bytes = 16;
    void* ptr = NULL;
    if (posix_memalign(&ptr, 16, bytes) != 0 || !ptr) return NULL;
    memset(ptr, 0, bytes);
    return (uint32_t*)ptr;
}

static inline uint32_t surf_hash(uint32_t va) {
    va ^= va >> 16;
    va *= 0x7feb352du;
    va ^= va >> 15;
    return va & WW_SURF_MASK;
}

static WWGapiSurface* find_surface(WWGapiState* g, uint32_t va) {
    if (!g || !va) return NULL;
    uint32_t idx = surf_hash(va);
    for (uint32_t step = 0; step < WW_MAX_SURFACES; step++) {
        WWGapiSurface* s = &g->surfaces[(idx + step) & WW_SURF_MASK];
        if (s->slot_state == 0) return NULL;
        if (s->slot_state == 1 && s->guest_va == va) return s;
    }
    return NULL;
}

static WWGapiSurface* get_or_create_surface(WWGapiState* g, uint32_t va) {
    if (!g || !va) return NULL;
    uint32_t idx = surf_hash(va);
    WWGapiSurface* first_tomb = NULL;
    for (uint32_t step = 0; step < WW_MAX_SURFACES; step++) {
        WWGapiSurface* s = &g->surfaces[(idx + step) & WW_SURF_MASK];
        if (s->slot_state == 1 && s->guest_va == va) return s;
        if (s->slot_state == 2 && !first_tomb) first_tomb = s;
        if (s->slot_state == 0) {
            WWGapiSurface* dst = first_tomb ? first_tomb : s;
            memset(dst, 0, sizeof(WWGapiSurface));
            dst->slot_state = 1;
            dst->guest_va = va;
            return dst;
        }
    }
    if (first_tomb) {
        memset(first_tomb, 0, sizeof(WWGapiSurface));
        first_tomb->slot_state = 1;
        first_tomb->guest_va = va;
        return first_tomb;
    }
    return NULL;
}

static void free_surface_pixels(WWGapiSurface* s) {
    if (!s) return;
    if (s->owns_pixels && s->pixels) free(s->pixels);
    s->pixels = NULL;
    s->owns_pixels = false;
    s->width = 0;
    s->height = 0;
}

void ww_gapidraw_init(WWProcess* p) {
    WWGapiState* g = (WWGapiState*)calloc(1, sizeof(WWGapiState));
    p->gapi_state = g;
    if (!g) return;
    g->disp_w = WW_SCREEN_W;
    g->disp_h = WW_SCREEN_H;
    g->target_fps = 60;
    g->backbuf = alloc_aligned_pixels(WW_SCREEN_W, WW_SCREEN_H);
    p->present_rgba = alloc_aligned_pixels(WW_SCREEN_W, WW_SCREEN_H);
}

void ww_gapidraw_shutdown(WWProcess* p) {
    WWGapiState* g = (WWGapiState*)p->gapi_state;
    if (g) {
        for (int i = 0; i < WW_MAX_SURFACES; i++) {
            if (g->surfaces[i].slot_state == 1) free_surface_pixels(&g->surfaces[i]);
        }
        free(g->backbuf);
        free(g);
        p->gapi_state = NULL;
    }
    free(p->present_rgba);
    p->present_rgba = NULL;
}

bool ww_gapidraw_get_dc_pixels(WWProcess* p, uint32_t hdc, uint32_t** out_rgba, int* out_w, int* out_h) {
    WWGapiState* g = (WWGapiState*)p->gapi_state;
    if (!g || !hdc) return false;
    for (int i = 0; i < WW_MAX_SURFACES; i++) {
        if (g->surfaces[i].slot_state == 1 && g->surfaces[i].active_dc == hdc) {
            *out_rgba = g->surfaces[i].pixels;
            *out_w = g->surfaces[i].width;
            *out_h = g->surfaces[i].height;
            g->surfaces[i].dirty = true;
            return true;
        }
    }
    return false;
}

// Color helper: Win32 COLORREF (0x00BBGGRR) == RGBA8888 low 24 bits on little-endian!
static inline uint32_t colorref_to_rgba(uint32_t cr) {
    return (cr & 0x00FFFFFFu) | 0xFF000000u;
}

static inline void get_clip_bounds(const WWGapiSurface* s, int* cl, int* ct, int* cr, int* cb) {
    if (s->has_clip) {
        *cl = s->clip_l < 0 ? 0 : s->clip_l;
        *ct = s->clip_t < 0 ? 0 : s->clip_t;
        *cr = s->clip_r > s->width ? s->width : s->clip_r;
        *cb = s->clip_b > s->height ? s->height : s->clip_b;
    } else {
        *cl = 0; *ct = 0; *cr = s->width; *cb = s->height;
    }
}

static inline uint32_t blend_pixel(uint32_t dst, uint32_t src, uint32_t a) {
    if (a >= 255u) return src | 0xFF000000u;
    if (a == 0u) return dst;
    uint32_t ia = 255u - a;
    uint32_t rb = (((src & 0x00FF00FFu) * a + (dst & 0x00FF00FFu) * ia + 0x00800080u) >> 8) & 0x00FF00FFu;
    uint32_t g  = ((((src >> 8) & 0xFFu) * a + ((dst >> 8) & 0xFFu) * ia + 128u) >> 8) & 0xFFu;
    return rb | (g << 8) | 0xFF000000u;
}

// Fast NEON scanline alpha-mask blitter: blends `n` pixels from `src` into `dst`
// using 8-bit grayscale mask from `mask` (low byte = R channel of grayscale PNG) * global `opacity` (0..255).
static void alpha_blend_row(uint32_t* dst, const uint32_t* src, const uint32_t* mask, int n, uint32_t opacity) {
    int x = 0;
#if defined(__aarch64__)
    if (opacity >= 255u) {
        for (; x + 8 <= n; x += 8) {
            uint8x8x4_t s = vld4_u8((const uint8_t*)(src + x));
            uint8x8x4_t d = vld4_u8((const uint8_t*)(dst + x));
            uint8x8x4_t m = vld4_u8((const uint8_t*)(mask + x));
            uint8x8_t a = m.val[0];
            uint8x8_t ia = vsub_u8(vdup_n_u8(255), a);
            uint16x8_t half = vdupq_n_u16(128);
            uint16x8_t r = vmlal_u8(vmlal_u8(half, s.val[0], a), d.val[0], ia);
            uint16x8_t g = vmlal_u8(vmlal_u8(half, s.val[1], a), d.val[1], ia);
            uint16x8_t b = vmlal_u8(vmlal_u8(half, s.val[2], a), d.val[2], ia);
            uint8x8x4_t out;
            out.val[0] = vshrn_n_u16(r, 8);
            out.val[1] = vshrn_n_u16(g, 8);
            out.val[2] = vshrn_n_u16(b, 8);
            out.val[3] = vdup_n_u8(255);
            vst4_u8((uint8_t*)(dst + x), out);
        }
    }
#endif
    for (; x < n; x++) {
        uint32_t a = mask[x] & 0xFFu;
        if (opacity < 255u) a = (a * opacity + 128u) >> 8;
        if (a == 0u) continue;
        if (a >= 255u) dst[x] = src[x] | 0xFF000000u;
        else dst[x] = blend_pixel(dst[x], src[x], a);
    }
}

static void colorkey_blit_row(uint32_t* dst, const uint32_t* src, int n, uint32_t ck_rgb, uint32_t opacity) {
    int x = 0;
#if defined(__aarch64__)
    if (opacity >= 255u) {
        uint32x4_t vmask = vdupq_n_u32(0x00FFFFFFu);
        uint32x4_t vck = vdupq_n_u32(ck_rgb & 0x00FFFFFFu);
        uint32x4_t vff = vdupq_n_u32(0xFF000000u);
        for (; x + 4 <= n; x += 4) {
            uint32x4_t s = vld1q_u32(src + x);
            uint32x4_t d = vld1q_u32(dst + x);
            uint32x4_t eq = vceqq_u32(vandq_u32(s, vmask), vck);
            uint32x4_t out = vbslq_u32(eq, d, vorrq_u32(s, vff));
            vst1q_u32(dst + x, out);
        }
    }
#endif
    for (; x < n; x++) {
        uint32_t sp = src[x];
        if ((sp & 0x00FFFFFFu) == ck_rgb) continue;
        if (opacity >= 255u) dst[x] = sp | 0xFF000000u;
        else dst[x] = blend_pixel(dst[x], sp, opacity);
    }
}

static void fill_rect_clipped(WWGapiSurface* dst, int l, int t, int r, int b, uint32_t rgba, uint32_t opacity) {
    if (!dst || !dst->pixels) return;
    int cl, ct, crb, cbb;
    get_clip_bounds(dst, &cl, &ct, &crb, &cbb);
    if (l < cl) l = cl;
    if (t < ct) t = ct;
    if (r > crb) r = crb;
    if (b > cbb) b = cbb;
    if (l >= r || t >= b) return;
    int n = r - l;
    for (int y = t; y < b; y++) {
        uint32_t* row = dst->pixels + y * dst->width + l;
        if (opacity >= 255u) {
            int x = 0;
#if defined(__aarch64__)
            uint32x4_t vc = vdupq_n_u32(rgba);
            for (; x + 4 <= n; x += 4) vst1q_u32(row + x, vc);
#endif
            for (; x < n; x++) row[x] = rgba;
        } else if (opacity > 0u) {
            for (int x = 0; x < n; x++) row[x] = blend_pixel(row[x], rgba, opacity);
        }
    }
    dst->dirty = true;
}

static void do_blt_fast(WWGapiSurface* dst, int dx, int dy, WWGapiSurface* src,
                        int sl, int st, int sr, int sb, uint32_t flags, uint32_t opacity) {
    if (!dst || !src || !dst->pixels || !src->pixels) return;
    if (sl < 0) { dx -= sl; sl = 0; }
    if (st < 0) { dy -= st; st = 0; }
    if (sr > src->width) sr = src->width;
    if (sb > src->height) sb = src->height;
    int bw = sr - sl, bh = sb - st;
    if (bw <= 0 || bh <= 0) return;

    int cl, ct, cr, cb;
    get_clip_bounds(dst, &cl, &ct, &cr, &cb);
    bool flip_x = (flags & GDBLTFAST_MIRRORLEFTRIGHT) != 0;
    bool flip_y = (flags & GDBLTFAST_MIRRORUPDOWN) != 0;
    bool use_ck = ((flags & GDBLTFAST_KEYSRC) != 0) && src->has_colorkey;
    uint32_t ck = src->colorkey_rgb & 0x00FFFFFFu;

    int x0 = dx < cl ? cl - dx : 0;
    int y0 = dy < ct ? ct - dy : 0;
    int x1 = (dx + bw > cr) ? (cr - dx) : bw;
    int y1 = (dy + bh > cb) ? (cb - dy) : bh;
    int rw = x1 - x0;
    if (rw <= 0 || y0 >= y1) return;

    bool self_rev_y = (dst->pixels == src->pixels) && !flip_y && (dy > st);
    int y_start = self_rev_y ? (y1 - 1) : y0;
    int y_end   = self_rev_y ? (y0 - 1) : y1;
    int y_step  = self_rev_y ? -1 : 1;

    for (int y = y_start; y != y_end; y += y_step) {
        int sy = flip_y ? (sb - 1 - y) : (st + y);
        uint32_t* drow = dst->pixels + (dy + y) * dst->width + (dx + x0);
        const uint32_t* sbase = src->pixels + sy * src->width;
        if (!flip_x) {
            const uint32_t* srow = sbase + sl + x0;
            if (!use_ck && opacity >= 255u) {
                if (dst->pixels == src->pixels) memmove(drow, srow, (size_t)rw * 4u);
                else memcpy(drow, srow, (size_t)rw * 4u);
            } else if (use_ck) {
                colorkey_blit_row(drow, srow, rw, ck, opacity);
            } else {
                for (int i = 0; i < rw; i++) drow[i] = blend_pixel(drow[i], srow[i], opacity);
            }
        } else {
            for (int i = 0; i < rw; i++) {
                uint32_t sp = sbase[sr - 1 - (x0 + i)];
                if (use_ck && (sp & 0x00FFFFFFu) == ck) continue;
                drow[i] = (opacity >= 255u) ? (sp | 0xFF000000u) : blend_pixel(drow[i], sp, opacity);
            }
        }
    }
    dst->dirty = true;
}

static void do_alpha_blt_fast(WWGapiSurface* dst, int dx, int dy,
                              WWGapiSurface* src, int sl, int st, int sr, int sb,
                              WWGapiSurface* alpha, int al, int at,
                              uint32_t flags, uint32_t opacity) {
    if (!dst || !src || !dst->pixels || !src->pixels) return;
    if (!alpha || !alpha->pixels) {
        do_blt_fast(dst, dx, dy, src, sl, st, sr, sb, flags, opacity);
        return;
    }
    if (sl < 0) { dx -= sl; al -= sl; sl = 0; }
    if (st < 0) { dy -= st; at -= st; st = 0; }
    if (al < 0) { dx -= al; sl -= al; al = 0; }
    if (at < 0) { dy -= at; st -= at; at = 0; }
    if (sr > src->width) sr = src->width;
    if (sb > src->height) sb = src->height;
    int bw = sr - sl, bh = sb - st;
    if (al >= alpha->width || at >= alpha->height) return;
    if (al + bw > alpha->width) bw = alpha->width - al;
    if (at + bh > alpha->height) bh = alpha->height - at;
    if (bw <= 0 || bh <= 0) return;

    int cl, ct, cr, cb;
    get_clip_bounds(dst, &cl, &ct, &cr, &cb);
    bool flip_x = (flags & GDALPHABLTFAST_MIRRORLEFTRIGHT) != 0;
    bool flip_y = (flags & GDALPHABLTFAST_MIRRORUPDOWN) != 0;

    int x0 = dx < cl ? cl - dx : 0;
    int y0 = dy < ct ? ct - dy : 0;
    int x1 = (dx + bw > cr) ? (cr - dx) : bw;
    int y1 = (dy + bh > cb) ? (cb - dy) : bh;
    int rw = x1 - x0;
    if (rw <= 0 || y0 >= y1) return;

    for (int y = y0; y < y1; y++) {
        int sy = flip_y ? (st + bh - 1 - y) : (st + y);
        int ay = flip_y ? (at + bh - 1 - y) : (at + y);
        uint32_t* drow = dst->pixels + (dy + y) * dst->width + (dx + x0);
        const uint32_t* sbase = src->pixels + sy * src->width;
        const uint32_t* abase = alpha->pixels + ay * alpha->width;
        if (!flip_x) {
            alpha_blend_row(drow, sbase + sl + x0, abase + al + x0, rw, opacity);
        } else {
            for (int i = 0; i < rw; i++) {
                int sx = sl + bw - 1 - (x0 + i);
                int ax = al + bw - 1 - (x0 + i);
                uint32_t a = abase[ax] & 0xFFu;
                if (opacity < 255u) a = (a * opacity + 128u) >> 8;
                if (a) drow[i] = blend_pixel(drow[i], sbase[sx], a);
            }
        }
    }
    dst->dirty = true;
}

static int line_outcode(int64_t x, int64_t y, int64_t cl, int64_t ct, int64_t cr, int64_t cb) {
    int code = 0;
    if (x < cl) code |= 1;
    else if (x > cr) code |= 2;
    if (y < ct) code |= 4;
    else if (y > cb) code |= 8;
    return code;
}

static void draw_line_clipped(WWGapiSurface* s, int x1, int y1, int x2, int y2, uint32_t rgba, uint32_t opacity) {
    int cl, ct, cr, cb;
    get_clip_bounds(s, &cl, &ct, &cr, &cb);
    if (cl >= cr || ct >= cb) return;

    // 64-bit Cohen-Sutherland clip prevents signed overflow & infinite loops on huge/INT_MIN coords
    int64_t ax = x1, ay = y1, bx = x2, by = y2;
    int64_t rmax = (int64_t)cr - 1, bmax = (int64_t)cb - 1;
    int c0 = line_outcode(ax, ay, cl, ct, rmax, bmax);
    int c1 = line_outcode(bx, by, cl, ct, rmax, bmax);
    for (int guard = 0; guard < 16; guard++) {
        if ((c0 | c1) == 0) break;
        if (c0 & c1) return;
        int out = c0 ? c0 : c1;
        int64_t nx = 0, ny = 0;
        if (out & 8) {
            if (by == ay) return;
            nx = ax + (bx - ax) * (bmax - ay) / (by - ay);
            ny = bmax;
        } else if (out & 4) {
            if (by == ay) return;
            nx = ax + (bx - ax) * (ct - ay) / (by - ay);
            ny = ct;
        } else if (out & 2) {
            if (bx == ax) return;
            ny = ay + (by - ay) * (rmax - ax) / (bx - ax);
            nx = rmax;
        } else {
            if (bx == ax) return;
            ny = ay + (by - ay) * (cl - ax) / (bx - ax);
            nx = cl;
        }
        if (out == c0) {
            ax = nx; ay = ny;
            c0 = line_outcode(ax, ay, cl, ct, rmax, bmax);
        } else {
            bx = nx; by = ny;
            c1 = line_outcode(bx, by, cl, ct, rmax, bmax);
        }
    }
    if ((c0 | c1) != 0) return;

    int cx = (int)ax, cy = (int)ay, ex = (int)bx, ey = (int)by;
    int dx = abs(ex - cx), sx = cx < ex ? 1 : -1;
    int dy = -abs(ey - cy), sy = cy < ey ? 1 : -1;
    int err = dx + dy;
    int max_steps = (cr - cl) + (cb - ct) + 8;
    for (int step = 0; step <= max_steps; step++) {
        if (cx >= cl && cx < cr && cy >= ct && cy < cb) {
            uint32_t* px = &s->pixels[cy * s->width + cx];
            *px = (opacity >= 255u) ? rgba : blend_pixel(*px, rgba, opacity);
        }
        if (cx == ex && cy == ey) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; cx += sx; }
        if (e2 <= dx) { err += dx; cy += sy; }
    }
    s->dirty = true;
}

static void read_rect_or_full(CpuContext* c, uint32_t rect_va, int w, int h, int* l, int* t, int* r, int* b) {
    if (rect_va) {
        *l = (int32_t)mem_rd32(c->mem, rect_va);
        *t = (int32_t)mem_rd32(c->mem, rect_va + 4u);
        *r = (int32_t)mem_rd32(c->mem, rect_va + 8u);
        *b = (int32_t)mem_rd32(c->mem, rect_va + 12u);
    } else {
        *l = 0; *t = 0; *r = w; *b = h;
    }
}

bool ww_gapidraw_call(WWProcess* p, const char* dll, const char* sym) {
    if (!dll || strcasecmp(dll, "gd204.dll") != 0) return false;
    WWGapiState* g = (WWGapiState*)p->gapi_state;
    CpuContext* c = &p->cpu;
    uint32_t this_va = c->ecx;

    // ---- Constructors & Destructors (0 args; ctors return `this` in EAX) ----
    if (!strcmp(sym, "??0CGapiDisplay@@QAE@XZ")) {
        g->display_va = this_va;
        ret_thiscall(c, 0, this_va);
        return true;
    }
    if (!strcmp(sym, "??1CGapiDisplay@@UAE@XZ") ||
        !strcmp(sym, "??0CGapiTimer@@QAE@XZ") || !strcmp(sym, "??1CGapiTimer@@UAE@XZ") ||
        !strcmp(sym, "??0CGapiInput@@QAE@XZ") || !strcmp(sym, "??1CGapiInput@@UAE@XZ")) {
        ret_thiscall(c, 0, this_va);
        return true;
    }
    if (!strcmp(sym, "??0CGapiSurface@@QAE@XZ")) {
        get_or_create_surface(g, this_va);
        ret_thiscall(c, 0, this_va);
        return true;
    }
    if (!strcmp(sym, "??1CGapiSurface@@UAE@XZ")) {
        WWGapiSurface* s = find_surface(g, this_va);
        if (s) {
            free_surface_pixels(s);
            s->slot_state = 2; // tombstone preserves probe chains
            s->guest_va = 0;
        }
        ret_thiscall(c, 0, 0u);
        return true;
    }

    // ---- CGapiDisplay ----
    if (!strcmp(sym, "?OpenDisplay@CGapiDisplay@@QAEJKPAUHWND__@@KKKKKK@Z")) {
        uint32_t w = arg_u32(c, 2);
        uint32_t h = arg_u32(c, 3);
        if (w > 0 && w <= 2048 && h > 0 && h <= 2048) {
            if ((int)w != g->disp_w || (int)h != g->disp_h) {
                g->disp_w = (int)w;
                g->disp_h = (int)h;
                free(g->backbuf);
                g->backbuf = alloc_aligned_pixels(g->disp_w, g->disp_h);
                free(p->present_rgba);
                p->present_rgba = alloc_aligned_pixels(g->disp_w, g->disp_h);
            }
        }
        fprintf(stderr, "[WWGapi] OpenDisplay %dx%d (flags=0x%x hwnd=0x%x)\n",
                g->disp_w, g->disp_h, arg_u32(c, 0), arg_u32(c, 1));
        if (atomic_load(&p->boot_stage) < 2) atomic_store(&p->boot_stage, 2);
        ret_thiscall(c, 8, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?SetDisplayMode@CGapiDisplay@@QAEJK@Z")) {
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?CloseDisplay@CGapiDisplay@@QAEJXZ") ||
        !strcmp(sym, "?RestoreAllVideoSurfaces@CGapiDisplay@@QAEJXZ") ||
        !strcmp(sym, "?SurfacesAreLost@CGapiDisplay@@QAEJXZ") ||
        !strcmp(sym, "?SuspendDisplay@CGapiDisplay@@QAEJXZ") ||
        !strcmp(sym, "?ResumeDisplay@CGapiDisplay@@QAEJXZ")) {
        ret_thiscall(c, 0, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?GetHWStatus@CGapiDisplay@@QAEJPAK@Z")) {
        uint32_t out_va = arg_u32(c, 0);
        if (out_va) mem_wr32(c->mem, out_va, 0u);
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?DeviceToLogical@CGapiDisplay@@QAEJPAUtagPOINT@@@Z")) {
        // Logical coordinates are already 1:1 800x600
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?GetBackBuffer@CGapiDisplay@@QAEJPAVCGapiSurface@@@Z")) {
        uint32_t surf_va = arg_u32(c, 0);
        WWGapiSurface* s = get_or_create_surface(g, surf_va);
        if (s) {
            free_surface_pixels(s);
            s->pixels = g->backbuf;
            s->owns_pixels = false;
            s->width = g->disp_w;
            s->height = g->disp_h;
            s->has_clip = false;
        }
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?Flip@CGapiDisplay@@QAEJXZ")) {
        if (g->backbuf && p->present_rgba) {
            memcpy(p->present_rgba, g->backbuf, (size_t)g->disp_w * (size_t)g->disp_h * 4u);
            p->frame_count++;
            p->frame_presented = true;
            if (!p->first_nonblack_presented) {
                if (atomic_load(&p->boot_stage) < 4) atomic_store(&p->boot_stage, 4);
                uint64_t sum = 0;
                int total_px = g->disp_w * g->disp_h;
                for (int i = 0; i < total_px; i += 61) {
                    sum += (p->present_rgba[i] & 0x00FFFFFFu);
                    if (sum > 4096u) {
                        p->first_nonblack_presented = true;
                        atomic_store(&p->boot_stage, 5);
                        fprintf(stderr, "[WWGapi] first non-black frame=%llu boot_assets=%d\n",
                                (unsigned long long)p->frame_count, atomic_load(&p->boot_assets_loaded));
                        break;
                    }
                }
            }
            if (p->on_present) {
                p->on_present(p->cb_user, p->present_rgba, g->disp_w, g->disp_h);
            }
        }
        if (p->max_frames > 0 && p->frame_count >= p->max_frames) {
            p->exit_code = 0;
            p->exited = true;
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
        }
        if (atomic_load(&p->quit_requested)) {
            p->exit_code = 0;
            p->exited = true;
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
        }
        ret_thiscall(c, 0, GD_OK);
        return true;
    }

    // ---- CGapiTimer ----
    if (!strcmp(sym, "?StartTimer@CGapiTimer@@QAEJK@Z")) {
        uint32_t fps = arg_u32(c, 0);
        g->target_fps = (fps >= 10 && fps <= 120) ? fps : 60;
        g->last_frame_us = ww_now_us(p);
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?WaitForNextFrame@CGapiTimer@@QAEJXZ")) {
        // Freeze simulation cleanly while Android activity is minimized/paused
        if (!p->headless_fast) {
            bool was_paused = false;
            while (atomic_load(&p->paused) && !atomic_load(&p->quit_requested)) {
                was_paused = true;
                usleep(16000);
            }
            if (was_paused) {
                g->last_frame_us = ww_now_us(p);
            }
        }
        if (atomic_load(&p->quit_requested)) {
            p->exit_code = 0;
            p->exited = true;
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
        }
        // Never return GD_WAIT (which makes game spin in Sleep(1)); pace cleanly!
        if (!p->headless_fast && g->target_fps > 0) {
            uint64_t frame_us = 1000000ull / (uint64_t)g->target_fps;
            uint64_t now = ww_now_us(p);
            if (now < g->last_frame_us + frame_us) {
                uint64_t rem = (g->last_frame_us + frame_us) - now;
                if (rem > 200 && rem < 50000) usleep((useconds_t)rem);
            }
            g->last_frame_us = ww_now_us(p);
        }
        ww_pump_messages(p);
        ret_thiscall(c, 0, GD_OK);
        return true;
    }

    // ---- CGapiInput ----
    if (!strcmp(sym, "?OpenInput@CGapiInput@@QAEJXZ")) {
        g->input_open = true;
        ret_thiscall(c, 0, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?CloseInput@CGapiInput@@QAEJXZ")) {
        g->input_open = false;
        ret_thiscall(c, 0, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?GetKeyList@CGapiInput@@QAEJPAU_GDKEYLIST@@@Z")) {
        uint32_t out_va = arg_u32(c, 0);
        if (out_va) {
            // Standard Win32 VK_* constants matching gd204.dll desktop defaults
            mem_wr32(c->mem, out_va + 0x00u, 0x26u); // vkUp = VK_UP
            mem_wr32(c->mem, out_va + 0x04u, 0x28u); // vkDown = VK_DOWN
            mem_wr32(c->mem, out_va + 0x08u, 0x25u); // vkLeft = VK_LEFT
            mem_wr32(c->mem, out_va + 0x0Cu, 0x27u); // vkRight = VK_RIGHT
            mem_wr32(c->mem, out_va + 0x10u, 0x20u); // vkA = VK_SPACE
            mem_wr32(c->mem, out_va + 0x14u, 0x11u); // vkB = VK_CONTROL
            mem_wr32(c->mem, out_va + 0x18u, 0x12u); // vkC = VK_MENU
            mem_wr32(c->mem, out_va + 0x1Cu, 0x0Du); // vkStart = VK_RETURN
        }
        ret_thiscall(c, 1, GD_OK);
        return true;
    }

    // ---- CGapiSurface ----
    if (!strcmp(sym, "?CreateSurface@CGapiSurface@@QAEJKKK@Z")) {
        // CreateSurface(dwFlags, dwWidth, dwHeight)
        uint32_t w = arg_u32(c, 1);
        uint32_t h = arg_u32(c, 2);
        WWGapiSurface* s = get_or_create_surface(g, this_va);
        if (!s || w == 0 || h == 0 || w > 4096 || h > 4096) {
            ret_thiscall(c, 3, GDERR_GENERIC);
            return true;
        }
        free_surface_pixels(s);
        s->pixels = alloc_aligned_pixels((int)w, (int)h);
        s->owns_pixels = true;
        s->width = (int)w;
        s->height = (int)h;
        s->has_clip = false;
        s->dirty = true;
        ret_thiscall(c, 3, s->pixels ? GD_OK : GDERR_GENERIC);
        return true;
    }
    if (!strcmp(sym, "?CreateSurface@CGapiSurface@@QAEJKPAEK@Z")) {
        // CreateSurface(dwFlags, BYTE* pMem, DWORD dwSize) — sniff magic bytes via stb_image!
        uint32_t mem_va = arg_u32(c, 1);
        uint32_t sz = arg_u32(c, 2);
        WWGapiSurface* s = get_or_create_surface(g, this_va);
        if (!s || !mem_va || sz == 0 || sz > 32 * 1024 * 1024) {
            ret_thiscall(c, 3, GDERR_GENERIC);
            return true;
        }
        int iw = 0, ih = 0, comp = 0;
        stbi_uc* rgba = stbi_load_from_memory(c->mem + mem_va, (int)sz, &iw, &ih, &comp, 4);
        uint32_t* fb_rgba = NULL;
        if (!rgba || iw <= 0 || ih <= 0) {
            if (rgba) { stbi_image_free(rgba); rgba = NULL; }
            if (p->on_decode_image) {
                fb_rgba = p->on_decode_image(p->cb_user, c->mem + mem_va, sz, &iw, &ih);
            }
#ifdef WW_HAVE_LIBJPEG
            if (!fb_rgba && sz >= 2 && mem_rd8(c->mem, mem_va) == 0xFF && mem_rd8(c->mem, mem_va + 1) == 0xD8) {
                fb_rgba = decode_jpeg_libjpeg(c->mem + mem_va, sz, &iw, &ih);
            }
#endif
        }
        if ((!rgba && !fb_rgba) || iw <= 0 || ih <= 0) {
            fprintf(stderr, "[WWGapi] image decode FAILED this=0x%08x mem=0x%08x sz=%u hdr=%02x%02x%02x%02x reason=%s\n",
                    this_va, mem_va, sz,
                    mem_rd8(c->mem, mem_va), mem_rd8(c->mem, mem_va + 1),
                    mem_rd8(c->mem, mem_va + 2), mem_rd8(c->mem, mem_va + 3),
                    stbi_failure_reason());
            free(fb_rgba);
            ret_thiscall(c, 3, GDERR_GENERIC);
            return true;
        }
        free_surface_pixels(s);
        s->pixels = alloc_aligned_pixels(iw, ih);
        if (s->pixels) {
            memcpy(s->pixels, rgba ? (const void*)rgba : (const void*)fb_rgba, (size_t)iw * (size_t)ih * 4u);
            s->owns_pixels = true;
            s->width = iw;
            s->height = ih;
            s->has_clip = false;
            s->dirty = true;
        }
        if (rgba) stbi_image_free(rgba);
        free(fb_rgba);
        if (s->pixels && !p->first_nonblack_presented) {
            atomic_fetch_add(&p->boot_assets_loaded, 1);
            if (atomic_load(&p->boot_stage) < 3) atomic_store(&p->boot_stage, 3);
        }
        ret_thiscall(c, 3, s->pixels ? GD_OK : GDERR_GENERIC);
        return true;
    }
    if (!strcmp(sym, "?GetWidth@CGapiSurface@@QAEKXZ")) {
        WWGapiSurface* s = find_surface(g, this_va);
        ret_thiscall(c, 0, s ? (uint32_t)s->width : 0u);
        return true;
    }
    if (!strcmp(sym, "?GetHeight@CGapiSurface@@QAEKXZ")) {
        WWGapiSurface* s = find_surface(g, this_va);
        ret_thiscall(c, 0, s ? (uint32_t)s->height : 0u);
        return true;
    }
    if (!strcmp(sym, "?SetColorKey@CGapiSurface@@QAEJK@Z")) {
        WWGapiSurface* s = get_or_create_surface(g, this_va);
        uint32_t cr = arg_u32(c, 0);
        if (s) {
            s->has_colorkey = true;
            s->colorkey_rgb = cr & 0x00FFFFFFu;
        }
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?SetClipper@CGapiSurface@@QAEJPAUtagRECT@@@Z")) {
        WWGapiSurface* s = get_or_create_surface(g, this_va);
        uint32_t r_va = arg_u32(c, 0);
        if (s) {
            if (r_va) {
                s->has_clip = true;
                s->clip_l = (int32_t)mem_rd32(c->mem, r_va);
                s->clip_t = (int32_t)mem_rd32(c->mem, r_va + 4u);
                s->clip_r = (int32_t)mem_rd32(c->mem, r_va + 8u);
                s->clip_b = (int32_t)mem_rd32(c->mem, r_va + 12u);
            } else {
                s->has_clip = false;
            }
        }
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?BltFast@CGapiSurface@@QAEJJJPAV1@PAUtagRECT@@KPAU_GDBLTFASTFX@@@Z")) {
        int dx = (int32_t)arg_u32(c, 0);
        int dy = (int32_t)arg_u32(c, 1);
        uint32_t src_va = arg_u32(c, 2);
        uint32_t sr_va = arg_u32(c, 3);
        uint32_t flags = arg_u32(c, 4);
        uint32_t fx_va = arg_u32(c, 5);
        WWGapiSurface* dst = find_surface(g, this_va);
        WWGapiSurface* src = find_surface(g, src_va);
        if (dst && dst->pixels) {
            int sl = 0, st = 0, sr = dst->width, sb = dst->height;
            if (src) read_rect_or_full(c, sr_va, src->width, src->height, &sl, &st, &sr, &sb);
            else if (sr_va) read_rect_or_full(c, sr_va, dst->width, dst->height, &sl, &st, &sr, &sb);
            uint32_t opacity = 255u;
            if ((flags & GDBLTFAST_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va + 4u); // GDBLTFASTFX.dwOpacity at +4 (dwFillColor at +0)
                if (opacity > 255u) opacity = 255u;
            }
            if ((flags & GDBLTFAST_COLORFILL) && fx_va) {
                // Westward sub_4c3360 draws translucent UI highlights, modal dimmers & tile overlays
                // via BltFast(x, y, dst, {0,0,w,h}, GDBLTFAST_COLORFILL|GDBLTFAST_OPACITY, &fx)!
                uint32_t fill_rgba = colorref_to_rgba(mem_rd32(c->mem, fx_va + 0u));
                int bw = sr - sl, bh = sb - st;
                if (bw > 0 && bh > 0) {
                    fill_rect_clipped(dst, dx, dy, dx + bw, dy + bh, fill_rgba, opacity);
                }
            } else if (src) {
                do_blt_fast(dst, dx, dy, src, sl, st, sr, sb, flags, opacity);
            }
        }
        ret_thiscall(c, 6, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?AlphaBltFast@CGapiSurface@@QAEJJJPAV1@PAUtagRECT@@01KPAU_GDALPHABLTFASTFX@@@Z")) {
        int dx = (int32_t)arg_u32(c, 0);
        int dy = (int32_t)arg_u32(c, 1);
        uint32_t src_va = arg_u32(c, 2);
        uint32_t sr_va = arg_u32(c, 3);
        uint32_t alpha_va = arg_u32(c, 4);
        uint32_t ar_va = arg_u32(c, 5);
        uint32_t flags = arg_u32(c, 6);
        uint32_t fx_va = arg_u32(c, 7);
        WWGapiSurface* dst = find_surface(g, this_va);
        WWGapiSurface* src = find_surface(g, src_va);
        WWGapiSurface* alpha = find_surface(g, alpha_va);
        if (dst && src) {
            int sl, st, sr, sb, al = 0, at = 0, ar = 0, ab = 0;
            read_rect_or_full(c, sr_va, src->width, src->height, &sl, &st, &sr, &sb);
            if (alpha) read_rect_or_full(c, ar_va, alpha->width, alpha->height, &al, &at, &ar, &ab);
            uint32_t opacity = 255u;
            if ((flags & GDALPHABLTFAST_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va);
                if (opacity > 255u) opacity = 255u;
            }
            do_alpha_blt_fast(dst, dx, dy, src, sl, st, sr, sb, alpha, al, at, flags, opacity);
        }
        ret_thiscall(c, 8, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?Blt@CGapiSurface@@QAEJPAUtagRECT@@PAV1@0KPAU_GDBLTFX@@@Z")) {
        uint32_t dr_va = arg_u32(c, 0);
        uint32_t src_va = arg_u32(c, 1);
        uint32_t sr_va = arg_u32(c, 2);
        uint32_t flags = arg_u32(c, 3);
        uint32_t fx_va = arg_u32(c, 4);
        WWGapiSurface* dst = find_surface(g, this_va);
        WWGapiSurface* src = find_surface(g, src_va);
        if (dst && src && dst->pixels && src->pixels) {
            int dl, dt, dr, db, sl, st, sr, sb;
            read_rect_or_full(c, dr_va, dst->width, dst->height, &dl, &dt, &dr, &db);
            read_rect_or_full(c, sr_va, src->width, src->height, &sl, &st, &sr, &sb);
            int dw = dr - dl, dh = db - dt, sw = sr - sl, sh = sb - st;
            uint32_t opacity = 255u;
            if ((flags & GDBLT_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va);
                if (opacity > 255u) opacity = 255u;
            }
            if ((flags & GDBLT_ROTATIONANGLE) && fx_va && dw > 0 && dh > 0 && sw > 0 && sh > 0) {
                // GapiDraw 2.04 GDBLT_ROTATIONANGLE (verified from sub_49d0b0):
                //   fx+0x08 = nRotationAngle (hundredths of a degree)
                //   fx+0x10 = ptRotationCenter.x (in dst_rect space; Westward passes 2*hot_x)
                //   fx+0x14 = ptRotationCenter.y (in dst_rect space; Westward passes 2*hot_y)
                int32_t angle_100 = (int32_t)mem_rd32(c->mem, fx_va + 8u);
                int32_t rcx = (int32_t)mem_rd32(c->mem, fx_va + 16u);
                int32_t rcy = (int32_t)mem_rd32(c->mem, fx_va + 20u);
                float rad = (float)angle_100 * (3.14159265f / 18000.0f);
                float ca = cosf(rad), sa = sinf(rad);
                float anchor_x = (float)(dl + rcx);
                float anchor_y = (float)(dt + rcy);
                float src_cx = (float)sl + (float)rcx * ((float)sw / (float)dw);
                float src_cy = (float)st + (float)rcy * ((float)sh / (float)dh);
                int cl, ct, cr, cb;
                get_clip_bounds(dst, &cl, &ct, &cr, &cb);
                int y0 = dt < ct ? ct : dt;
                int y1 = db > cb ? cb : db;
                int x0 = dl < cl ? cl : dl;
                int x1 = dr > cr ? cr : dr;
                bool use_ck = ((flags & GDBLT_KEYSRC) != 0) && src->has_colorkey;
                uint32_t ck = src->colorkey_rgb & 0x00FFFFFFu;
                for (int y = y0; y < y1; y++) {
                    float dyf = (float)y - anchor_y;
                    uint32_t* drow = dst->pixels + y * dst->width;
                    for (int x = x0; x < x1; x++) {
                        float dxf = (float)x - anchor_x;
                        int sx = (int)floorf(src_cx + dxf * ca + dyf * sa + 0.5f);
                        int sy = (int)floorf(src_cy - dxf * sa + dyf * ca + 0.5f);
                        if (sx < sl || sx >= sr || sy < st || sy >= sb) continue;
                        if (sx < 0 || sx >= src->width || sy < 0 || sy >= src->height) continue;
                        uint32_t sp = src->pixels[sy * src->width + sx];
                        if (use_ck && (sp & 0x00FFFFFFu) == ck) continue;
                        drow[x] = (opacity >= 255u) ? (sp | 0xFF000000u) : blend_pixel(drow[x], sp, opacity);
                    }
                }
                dst->dirty = true;
            } else if (dw == sw && dh == sh) {
                uint32_t bf = ((flags & GDBLT_KEYSRC) ? GDBLTFAST_KEYSRC : 0u) |
                              ((flags & GDBLT_MIRRORLEFTRIGHT) ? GDBLTFAST_MIRRORLEFTRIGHT : 0u) |
                              ((flags & GDBLT_MIRRORUPDOWN) ? GDBLTFAST_MIRRORUPDOWN : 0u);
                do_blt_fast(dst, dl, dt, src, sl, st, sr, sb, bf, opacity);
            } else if (dw > 0 && dh > 0 && sw > 0 && sh > 0) {
                int cl, ct, cr, cb;
                get_clip_bounds(dst, &cl, &ct, &cr, &cb);
                bool use_ck = ((flags & GDBLT_KEYSRC) != 0) && src->has_colorkey;
                uint32_t ck = src->colorkey_rgb & 0x00FFFFFFu;
                for (int y = 0; y < dh; y++) {
                    int dy = dt + y;
                    if (dy < ct || dy >= cb) continue;
                    int sy = st + (y * sh) / dh;
                    if (sy < 0 || sy >= src->height) continue;
                    const uint32_t* srow = src->pixels + sy * src->width;
                    uint32_t* drow = dst->pixels + dy * dst->width;
                    for (int x = 0; x < dw; x++) {
                        int dx = dl + x;
                        if (dx < cl || dx >= cr) continue;
                        int sx = sl + (x * sw) / dw;
                        if (sx < 0 || sx >= src->width) continue;
                        uint32_t sp = srow[sx];
                        if (use_ck && (sp & 0x00FFFFFFu) == ck) continue;
                        drow[dx] = (opacity >= 255u) ? (sp | 0xFF000000u) : blend_pixel(drow[dx], sp, opacity);
                    }
                }
                dst->dirty = true;
            }
        }
        ret_thiscall(c, 5, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?FillRect@CGapiSurface@@QAEJPAUtagRECT@@KKPAU_GDFILLRECTFX@@@Z")) {
        uint32_t r_va = arg_u32(c, 0);
        uint32_t cr = arg_u32(c, 1);
        uint32_t flags = arg_u32(c, 2);
        uint32_t fx_va = arg_u32(c, 3);
        WWGapiSurface* dst = find_surface(g, this_va);
        if (dst && dst->pixels) {
            int l, t, r, b;
            read_rect_or_full(c, r_va, dst->width, dst->height, &l, &t, &r, &b);
            uint32_t opacity = 255u;
            if ((flags & GDFILLRECT_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va);
                if (opacity > 255u) opacity = 255u;
            }
            fill_rect_clipped(dst, l, t, r, b, colorref_to_rgba(cr), opacity);
        }
        ret_thiscall(c, 4, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?DrawRect@CGapiSurface@@QAEJPAUtagRECT@@KKPAU_GDLINEFX@@@Z")) {
        uint32_t r_va = arg_u32(c, 0);
        uint32_t cr = arg_u32(c, 1);
        uint32_t flags = arg_u32(c, 2);
        uint32_t fx_va = arg_u32(c, 3);
        WWGapiSurface* dst = find_surface(g, this_va);
        if (dst && dst->pixels) {
            int l, t, r, b;
            read_rect_or_full(c, r_va, dst->width, dst->height, &l, &t, &r, &b);
            uint32_t opacity = 255u;
            if ((flags & GDLINE_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va);
                if (opacity > 255u) opacity = 255u;
            }
            uint32_t rgba = colorref_to_rgba(cr);
            if (l < r && t < b) {
                draw_line_clipped(dst, l, t, r - 1, t, rgba, opacity);
                if (b - 1 > t) draw_line_clipped(dst, l, b - 1, r - 1, b - 1, rgba, opacity);
                if (b - 2 >= t + 1) {
                    draw_line_clipped(dst, l, t + 1, l, b - 2, rgba, opacity);
                    if (r - 1 > l) draw_line_clipped(dst, r - 1, t + 1, r - 1, b - 2, rgba, opacity);
                }
            }
        }
        ret_thiscall(c, 4, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?DrawLine@CGapiSurface@@QAEJJJJJKKPAU_GDLINEFX@@@Z")) {
        int x1 = (int32_t)arg_u32(c, 0);
        int y1 = (int32_t)arg_u32(c, 1);
        int x2 = (int32_t)arg_u32(c, 2);
        int y2 = (int32_t)arg_u32(c, 3);
        uint32_t cr = arg_u32(c, 4);
        uint32_t flags = arg_u32(c, 5);
        uint32_t fx_va = arg_u32(c, 6);
        WWGapiSurface* dst = find_surface(g, this_va);
        if (dst && dst->pixels) {
            uint32_t opacity = 255u;
            if ((flags & GDLINE_OPACITY) && fx_va) {
                opacity = mem_rd32(c->mem, fx_va);
                if (opacity > 255u) opacity = 255u;
            }
            draw_line_clipped(dst, x1, y1, x2, y2, colorref_to_rgba(cr), opacity);
        }
        ret_thiscall(c, 7, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?GetPixel@CGapiSurface@@QAEJJJPAK@Z")) {
        int x = (int32_t)arg_u32(c, 0);
        int y = (int32_t)arg_u32(c, 1);
        uint32_t out_va = arg_u32(c, 2);
        WWGapiSurface* s = find_surface(g, this_va);
        uint32_t cr = 0;
        if (s && s->pixels && x >= 0 && x < s->width && y >= 0 && y < s->height) {
            cr = s->pixels[y * s->width + x] & 0x00FFFFFFu;
        }
        if (out_va) mem_wr32(c->mem, out_va, cr);
        ret_thiscall(c, 3, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?SetPixel@CGapiSurface@@QAEJJJK@Z")) {
        int x = (int32_t)arg_u32(c, 0);
        int y = (int32_t)arg_u32(c, 1);
        uint32_t cr = arg_u32(c, 2);
        WWGapiSurface* s = find_surface(g, this_va);
        if (s && s->pixels && x >= 0 && x < s->width && y >= 0 && y < s->height) {
            s->pixels[y * s->width + x] = colorref_to_rgba(cr);
            s->dirty = true;
        }
        ret_thiscall(c, 3, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?GetDC@CGapiSurface@@QAEJPAPAUHDC__@@@Z")) {
        uint32_t out_va = arg_u32(c, 0);
        WWGapiSurface* s = get_or_create_surface(g, this_va);
        uint32_t hdc = ww_gdi_alloc_surface_dc(p, this_va);
        if (s) s->active_dc = hdc;
        if (out_va) mem_wr32(c->mem, out_va, hdc);
        ret_thiscall(c, 1, hdc ? GD_OK : GDERR_GENERIC);
        return true;
    }
    if (!strcmp(sym, "?ReleaseDC@CGapiSurface@@QAEJPAUHDC__@@@Z")) {
        uint32_t hdc = arg_u32(c, 0);
        WWGapiSurface* s = find_surface(g, this_va);
        if (s && s->active_dc == hdc) s->active_dc = 0;
        ww_gdi_free_dc(p, hdc);
        ret_thiscall(c, 1, GD_OK);
        return true;
    }
    if (!strcmp(sym, "?SaveSurface@CGapiSurface@@QAEJPBDK@Z")) {
        ret_thiscall(c, 2, GD_OK);
        return true;
    }

    return false;
}
