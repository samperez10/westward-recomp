#include "ww_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// GDI32 shim for Westward's 9 GDI32 imports:
//   GetDeviceCaps, CreateFontIndirectW, SelectObject, DeleteObject,
//   SetTextColor, SetBkColor, TextOutW, GetTextExtentPoint32W, EnumFontFamiliesExW.
// Renders clean bitmap text directly onto CGapiSurface RGBA8888 buffers via GetDC/ReleaseDC.

#define WW_MAX_GDI_OBJS 256
#define WW_MAX_DCS      64

typedef struct {
    bool used;
    int height;
    int weight;
    char face[64];
} WWGdiFont;

typedef struct {
    bool used;
    uint32_t surf_va;    // Backing CGapiSurface* (0 if window DC)
    uint32_t hwnd;
    uint32_t sel_font;
    uint32_t text_color; // COLORREF 0x00BBGGRR
    uint32_t bk_color;
} WWGdiDc;

typedef struct {
    WWGdiFont fonts[WW_MAX_GDI_OBJS];
    WWGdiDc dcs[WW_MAX_DCS];
} WWGdiState;

// Compact 5x7 ASCII bitmap font (32..126) scaled cleanly to requested font height
static const uint8_t k_font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},{0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40},{0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},{0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00},{0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},{0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},{0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08},
};

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

void ww_gdi_init(WWProcess* p) {
    WWGdiState* g = (WWGdiState*)calloc(1, sizeof(WWGdiState));
    p->gdi_state = g;
    if (!g) return;
    // Default stock font at handle 0x80000001
    g->fonts[1].used = true;
    g->fonts[1].height = 14;
    g->fonts[1].weight = 400;
    strcpy(g->fonts[1].face, "Arial");
}

void ww_gdi_shutdown(WWProcess* p) {
    free(p->gdi_state);
    p->gdi_state = NULL;
}

static uint32_t alloc_dc_slot(WWProcess* p, uint32_t surf_va, uint32_t hwnd) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g) return 0;
    for (int i = 1; i < WW_MAX_DCS; i++) {
        if (!g->dcs[i].used) {
            memset(&g->dcs[i], 0, sizeof(WWGdiDc));
            g->dcs[i].used = true;
            g->dcs[i].surf_va = surf_va;
            g->dcs[i].hwnd = hwnd;
            g->dcs[i].sel_font = 0x80000001u;
            g->dcs[i].text_color = 0x00FFFFFFu;
            g->dcs[i].bk_color = 0x00000000u;
            return 0x81000000u + (uint32_t)i;
        }
    }
    return 0;
}

uint32_t ww_gdi_alloc_surface_dc(WWProcess* p, uint32_t surf_va) {
    return alloc_dc_slot(p, surf_va, 0);
}

uint32_t ww_gdi_get_window_dc(WWProcess* p, uint32_t hwnd) {
    return alloc_dc_slot(p, 0, hwnd);
}

void ww_gdi_free_dc(WWProcess* p, uint32_t hdc) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hdc < 0x81000001u || hdc >= 0x81000000u + WW_MAX_DCS) return;
    g->dcs[hdc - 0x81000000u].used = false;
}

static WWGdiDc* get_dc(WWProcess* p, uint32_t hdc) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hdc < 0x81000001u || hdc >= 0x81000000u + WW_MAX_DCS) return NULL;
    WWGdiDc* dc = &g->dcs[hdc - 0x81000000u];
    return dc->used ? dc : NULL;
}

static WWGdiFont* get_font(WWProcess* p, uint32_t hfont) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hfont < 0x80000001u || hfont >= 0x80000000u + WW_MAX_GDI_OBJS) return &g->fonts[1];
    WWGdiFont* f = &g->fonts[hfont - 0x80000000u];
    return f->used ? f : &g->fonts[1];
}

static int font_scale_for(const WWGdiFont* f) {
    int h = f ? f->height : 14;
    if (h < 0) h = -h;
    int s = (h + 3) / 7;
    return s < 1 ? 1 : (s > 4 ? 4 : s);
}

bool ww_gdi_call(WWProcess* p, const char* dll, const char* sym) {
    if (!dll || strcasecmp(dll, "GDI32.dll") != 0) return false;
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    CpuContext* c = &p->cpu;

    if (!strcmp(sym, "GetDeviceCaps")) {
        uint32_t idx = arg_u32(c, 1);
        uint32_t val = 0;
        if (idx == 12u) val = 32u;      // BITSPIXEL = 32 (passes Westward >=16 && !=24 check!)
        else if (idx == 14u) val = 1u;  // PLANES = 1
        else if (idx == 8u) val = WW_SCREEN_W;
        else if (idx == 10u) val = WW_SCREEN_H;
        else if (idx == 88u || idx == 90u) val = 96u; // LOGPIXELSX/Y
        ret_stdcall(c, 2, val);
        return true;
    }

    if (!strcmp(sym, "CreateFontIndirectW")) {
        uint32_t lf_va = arg_u32(c, 0);
        int slot = -1;
        for (int i = 2; i < WW_MAX_GDI_OBJS; i++) {
            if (!g->fonts[i].used) { slot = i; break; }
        }
        if (slot < 0) { ret_stdcall(c, 1, 0x80000001u); return true; }
        WWGdiFont* f = &g->fonts[slot];
        memset(f, 0, sizeof(*f));
        f->used = true;
        int32_t lf_h = lf_va ? (int32_t)mem_rd32(c->mem, lf_va) : 14;
        f->height = lf_h < 0 ? -lf_h : (lf_h > 0 ? lf_h : 14);
        f->weight = lf_va ? (int)mem_rd32(c->mem, lf_va + 16u) : 400;
        if (lf_va) {
            for (int i = 0; i < 31; i++) {
                uint16_t wch = mem_rd16(c->mem, lf_va + 28u + (uint32_t)i * 2u);
                f->face[i] = (wch && wch < 128) ? (char)wch : '\0';
                if (!wch) break;
            }
        }
        ret_stdcall(c, 1, 0x80000000u + (uint32_t)slot);
        return true;
    }

    if (!strcmp(sym, "SelectObject")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t obj = arg_u32(c, 1);
        uint32_t prev = dc ? dc->sel_font : 0x80000001u;
        if (dc && obj >= 0x80000001u) dc->sel_font = obj;
        ret_stdcall(c, 2, prev);
        return true;
    }

    if (!strcmp(sym, "DeleteObject")) {
        uint32_t obj = arg_u32(c, 0);
        if (obj >= 0x80000002u && obj < 0x80000000u + WW_MAX_GDI_OBJS) {
            g->fonts[obj - 0x80000000u].used = false;
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }

    if (!strcmp(sym, "SetTextColor")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t prev = dc ? dc->text_color : 0u;
        if (dc) dc->text_color = arg_u32(c, 1);
        ret_stdcall(c, 2, prev);
        return true;
    }

    if (!strcmp(sym, "SetBkColor")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t prev = dc ? dc->bk_color : 0u;
        if (dc) dc->bk_color = arg_u32(c, 1);
        ret_stdcall(c, 2, prev);
        return true;
    }

    if (!strcmp(sym, "GetTextExtentPoint32W")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        int32_t count = (int32_t)arg_u32(c, 2);
        uint32_t sz_va = arg_u32(c, 3);
        const WWGdiFont* f = get_font(p, dc ? dc->sel_font : 0x80000001u);
        int sc = font_scale_for(f);
        if (count < 0) count = 0;
        if (sz_va) {
            mem_wr32(c->mem, sz_va, (uint32_t)(count * 6 * sc));
            mem_wr32(c->mem, sz_va + 4u, (uint32_t)(8 * sc));
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }

    if (!strcmp(sym, "TextOutW")) {
        uint32_t hdc = arg_u32(c, 0);
        int32_t x = (int32_t)arg_u32(c, 1);
        int32_t y = (int32_t)arg_u32(c, 2);
        uint32_t str_va = arg_u32(c, 3);
        int32_t count = (int32_t)arg_u32(c, 4);
        WWGdiDc* dc = get_dc(p, hdc);
        uint32_t* pixels = NULL;
        int w = 0, h = 0;
        if (dc && str_va && count > 0 && ww_gapidraw_get_dc_pixels(p, hdc, &pixels, &w, &h) && pixels) {
            const WWGdiFont* f = get_font(p, dc->sel_font);
            int sc = font_scale_for(f);
            // COLORREF 0x00BBGGRR -> RGBA8888 (little-endian: R in low byte, A in high byte)
            uint32_t cr = dc->text_color;
            uint32_t fg = (cr & 0x00FFFFFFu) | 0xFF000000u;
            int cx = x;
            for (int i = 0; i < count; i++) {
                uint16_t ch = mem_rd16(c->mem, str_va + (uint32_t)i * 2u);
                if (ch < 32 || ch > 126) ch = ' ';
                const uint8_t* glyph = k_font5x7[ch - 32];
                for (int col = 0; col < 5; col++) {
                    uint8_t bits = glyph[col];
                    for (int row = 0; row < 7; row++) {
                        if (!(bits & (1u << row))) continue;
                        for (int dy = 0; dy < sc; dy++) {
                            int py = y + row * sc + dy;
                            if (py < 0 || py >= h) continue;
                            for (int dx = 0; dx < sc; dx++) {
                                int px = cx + col * sc + dx;
                                if (px >= 0 && px < w) pixels[py * w + px] = fg;
                            }
                        }
                    }
                }
                cx += 6 * sc;
            }
        }
        ret_stdcall(c, 5, 1u);
        return true;
    }

    if (!strcmp(sym, "EnumFontFamiliesExW")) {
        ret_stdcall(c, 5, 1u);
        return true;
    }

    return false;
}
