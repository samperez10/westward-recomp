#include "ww_runtime.h"
#include "securom_f_table.h"
#include <stdio.h>
#include <stdlib.h>

static inline uint32_t rol32(uint32_t x, uint32_t n) {
    n &= 31u;
    return n ? ((x << n) | (x >> (32u - n))) : x;
}

static inline uint32_t ror32(uint32_t x, uint32_t n) {
    n &= 31u;
    return n ? ((x >> n) | (x << (32u - n))) : x;
}

// O(log N) lookup & execution of SecuROM's 5 Idiom F wrappers:
//   0x0053c980, 0x0053c9e0, 0x0053cb90, 0x0053cc20, 0x0053ddf0
// __stdcall(uint32_t desc_va, uint32_t ptr_va) -> returns constant in EAX,
// preserves all other registers & EFLAGS, and optionally applies 1 ALU op to *(ptr_va + off).
bool ww_securom_f_dispatch(WWProcess* p, uint32_t va) {
    if (va != 0x0053c980u && va != 0x0053c9e0u && va != 0x0053cb90u &&
        va != 0x0053cc20u && va != 0x0053ddf0u) {
        return false;
    }
    CpuContext* c = &p->cpu;
    uint32_t desc = mem_rd32(c->mem, c->esp + 4u);
    uint32_t ptr  = mem_rd32(c->mem, c->esp + 8u);

    uint32_t lo = 0, hi = WW_SECUROM_F_COUNT;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mdesc = k_securom_f_table[mid].desc;
        if (mdesc == desc) {
            const WWSecuromFEntry* e = &k_securom_f_table[mid];
            if (e->op != 0 && ptr != 0) {
                uint32_t ea = (uint32_t)((int32_t)ptr + e->off);
                uint32_t x = mem_rd32(c->mem, ea);
                uint32_t y = x;
                switch (e->op) {
                    case 1: y = e->imm; break;
                    case 2: y = x + e->imm; break;
                    case 3: y = x ^ e->imm; break;
                    case 4: y = e->imm - x; break;
                    case 5: y = x << (e->imm & 31u); break;
                    case 6: y = x >> (e->imm & 31u); break;
                    case 7: y = (uint32_t)((int32_t)x >> (e->imm & 31u)); break;
                    case 8: y = rol32(x, e->imm); break;
                    case 9: y = ror32(x, e->imm); break;
                    default: break;
                }
                mem_wr32(c->mem, ea, y);
            }
            c->eax = e->eax;
            c->esp += 12u; // pop ret_addr + 2 stdcall args
            return true;
        }
        if (mdesc < desc) lo = mid + 1u;
        else hi = mid;
    }
    fprintf(stderr, "[WW] Unknown SecuROM Idiom F descriptor 0x%08x (ptr=0x%08x)\n", desc, ptr);
    recomp_unimplemented(c, va, "unknown SecuROM Idiom F descriptor");
    return true;
}

bool recomp_cheat_hook(CpuContext* ctx, uint32_t va, void (*orig)(CpuContext*)) {
    WWProcess* p = (WWProcess*)ctx;
    if (va == 0x00499480u) {
        // UIEditBox::SetFocus(bool focused) — __thiscall (ecx = this, [esp+4] = focused)
        uint8_t focused = mem_rd8(ctx->mem, ctx->esp + 4u);
        uint32_t box_va = ctx->ecx;
        if (focused) {
            p->ime_visible = true;
            p->ime_box_va = box_va;
            p->ime_numeric = (mem_rd8(ctx->mem, box_va + 0x000000b0u) != 0);
            if (mem_rd32(ctx->mem, box_va + 0x000000fcu) != 0) {
                p->ime_x = (int16_t)mem_rd16(ctx->mem, box_va + 0x00000104u);
                p->ime_y = (int16_t)mem_rd16(ctx->mem, box_va + 0x00000106u);
                p->ime_w = (uint16_t)mem_rd16(ctx->mem, box_va + 0x00000108u);
                p->ime_h = (uint16_t)mem_rd16(ctx->mem, box_va + 0x0000010au);
            } else {
                p->ime_x = (int32_t)mem_rd32(ctx->mem, box_va + 0x00000048u);
                p->ime_y = (int32_t)mem_rd32(ctx->mem, box_va + 0x0000004cu);
                p->ime_w = (int32_t)mem_rd32(ctx->mem, box_va + 0x00000050u);
                p->ime_h = (int32_t)mem_rd32(ctx->mem, box_va + 0x00000054u);
            }
        } else if (p->ime_box_va == box_va) {
            p->ime_visible = false;
            p->ime_box_va = 0;
        }
        orig(ctx);
        return true;
    }
    if (va == 0x00499b30u) {
        // UIEditBox::~UIEditBox() — dismiss IME if the active text box is torn down
        if (p->ime_box_va == ctx->ecx) {
            p->ime_visible = false;
            p->ime_box_va = 0;
        }
        orig(ctx);
        return true;
    }
    if (va == 0x004099f0u) {
        // StateMenu::Update() — running on Main Menu
        p->last_menu_frame = p->frame_count;
        orig(ctx);
        return true;
    }
    if (va == 0x00435950u) {
        // Camera::Update() — running ONLY during active town gameplay (never intro logos/menu/world map)
        p->last_gameplay_frame = p->frame_count;
        orig(ctx);
        return true;
    }
    if (va == 0x004a5e10u) {
        // CursorManager::Render() — in Android touch mode, hide only the stale idle cursor sprite
        // ([this+0]) when no finger is touching and no hardware mouse is active. Ground click rings
        // ([this+0x0c]), building blueprints, unit highlights, and active drag cursors stay 100% intact!
        uint32_t cm_va = ctx->ecx;
        if (p->touch_mode && !p->touch_down && !p->hw_mouse_active &&
            cm_va >= 0x00400000u && cm_va < WW_HEAP_LIMIT) {
            uint32_t saved_cursor = mem_rd32(ctx->mem, cm_va);
            mem_wr32(ctx->mem, cm_va, 0u);
            orig(ctx);
            mem_wr32(ctx->mem, cm_va, saved_cursor);
            return true;
        }
        orig(ctx);
        return true;
    }
    if (va == 0x0049f940u) {
        // UIText::SetText(const WString&) — append " - xnote12" to Main Menu lower-left versiontext
        if (mem_rd32(ctx->mem, ctx->esp) == 0x004056d7u) {
            uint32_t ws_va = mem_rd32(ctx->mem, ctx->esp + 4u);
            if (ws_va >= 0x00400000u && ws_va < WW_HEAP_LIMIT) {
                uint32_t old_len = mem_rd32(ctx->mem, ws_va);
                uint32_t old_buf = mem_rd32(ctx->mem, ws_va + 4u);
                static const char kSuffix[] = " - xnote12";
                const uint32_t suf_len = (uint32_t)(sizeof(kSuffix) - 1);
                if (old_len <= 128u && old_buf >= 0x00400000u && old_buf < WW_HEAP_LIMIT) {
                    uint32_t new_len = old_len + suf_len;
                    uint32_t new_ws  = ww_heap_alloc(p, 8u, false);
                    uint32_t new_buf = ww_heap_alloc(p, (new_len + 1u) * 2u, false);
                    if (new_ws && new_buf) {
                        for (uint32_t i = 0; i < old_len; i++) {
                            mem_wr16(ctx->mem, new_buf + i * 2u, mem_rd16(ctx->mem, old_buf + i * 2u));
                        }
                        for (uint32_t i = 0; i < suf_len; i++) {
                            mem_wr16(ctx->mem, new_buf + (old_len + i) * 2u, (uint16_t)(uint8_t)kSuffix[i]);
                        }
                        mem_wr16(ctx->mem, new_buf + new_len * 2u, 0u);
                        mem_wr32(ctx->mem, new_ws + 0u, new_len);
                        mem_wr32(ctx->mem, new_ws + 4u, new_buf);
                        mem_wr32(ctx->mem, ctx->esp + 4u, new_ws);
                        orig(ctx);
                        ww_heap_free(p, new_buf);
                        ww_heap_free(p, new_ws);
                        return true;
                    }
                    if (new_buf) ww_heap_free(p, new_buf);
                    if (new_ws)  ww_heap_free(p, new_ws);
                }
            }
        }
        orig(ctx);
        return true;
    }
    if (va == 0x004bae40u) {
        // CGapiApplication::OnStylusMove(int x, int y) — eliminate 1-frame mouse lag
        // by immediately mirroring [app + 0x88/0x8c] into BoomtownApp's GetMouseX/Y (+0x218/0x21c)
        uint32_t gapi_app = ctx->ecx;
        orig(ctx);
        if (gapi_app >= 0x00400000u && gapi_app < WW_HEAP_LIMIT) {
            uint32_t app = mem_rd32(ctx->mem, gapi_app + 0x000002f8u);
            if (app >= 0x00400000u && app < WW_HEAP_LIMIT) {
                uint32_t mx = mem_rd32(ctx->mem, app + 0x00000088u);
                uint32_t my = mem_rd32(ctx->mem, app + 0x0000008cu);
                mem_wr32(ctx->mem, app + 0x00000218u, mx);
                mem_wr32(ctx->mem, app + 0x0000021cu, my);
            }
        }
        return true;
    }
    return false;
}
