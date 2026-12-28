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

static bool call_with_temp_wstring(WWProcess* p, CpuContext* ctx, void (*orig)(CpuContext*),
                                   const uint16_t* chars, uint32_t len) {
    uint32_t new_ws  = ww_heap_alloc(p, 8u, false);
    uint32_t new_buf = ww_heap_alloc(p, (len + 1u) * 2u, false);
    if (!new_ws || !new_buf) {
        if (new_buf) ww_heap_free(p, new_buf);
        if (new_ws)  ww_heap_free(p, new_ws);
        return false;
    }
    for (uint32_t i = 0; i < len; i++) {
        mem_wr16(ctx->mem, new_buf + i * 2u, chars[i]);
    }
    mem_wr16(ctx->mem, new_buf + len * 2u, 0u);
    mem_wr32(ctx->mem, new_ws + 0u, len);
    mem_wr32(ctx->mem, new_ws + 4u, new_buf);
    mem_wr32(ctx->mem, ctx->esp + 4u, new_ws);
    orig(ctx);
    ww_heap_free(p, new_buf);
    ww_heap_free(p, new_ws);
    return true;
}

static bool call_with_xnote12_suffix(WWProcess* p, CpuContext* ctx, void (*orig)(CpuContext*)) {
    uint32_t ws_va = mem_rd32(ctx->mem, ctx->esp + 4u);
    if (ws_va < 0x00400000u || ws_va >= WW_HEAP_LIMIT) return false;
    uint32_t old_len = mem_rd32(ctx->mem, ws_va);
    uint32_t old_buf = mem_rd32(ctx->mem, ws_va + 4u);
    static const char kSuffix[] = " - xnote12";
    const uint32_t suf_len = (uint32_t)(sizeof(kSuffix) - 1);
    if (old_len == 0u || old_len > 128u || old_buf < 0x00400000u || old_buf >= WW_HEAP_LIMIT) return false;
    uint16_t tmp[160];
    for (uint32_t i = 0; i < old_len; i++) tmp[i] = mem_rd16(ctx->mem, old_buf + i * 2u);
    // Avoid double-appending if already suffixed
    if (old_len >= suf_len) {
        bool already = true;
        for (uint32_t i = 0; i < suf_len; i++) {
            if (tmp[old_len - suf_len + i] != (uint16_t)(uint8_t)kSuffix[i]) { already = false; break; }
        }
        if (already) return false;
    }
    for (uint32_t i = 0; i < suf_len; i++) tmp[old_len + i] = (uint16_t)(uint8_t)kSuffix[i];
    return call_with_temp_wstring(p, ctx, orig, tmp, old_len + suf_len);
}

static bool match_ascii_u16(const uint8_t* mem, uint32_t buf_va, uint32_t pos, const char* pat, uint32_t pat_len) {
    for (uint32_t i = 0; i < pat_len; i++) {
        if (mem_rd16(mem, buf_va + (pos + i) * 2u) != (uint16_t)(uint8_t)pat[i]) return false;
    }
    return true;
}

// Cleanly rename PC-specific "Exit to Windows" / "exit to Windows" UI strings to Android-friendly equivalents.
static bool call_with_exit_rename(WWProcess* p, CpuContext* ctx, void (*orig)(CpuContext*)) {
    uint32_t ws_va = mem_rd32(ctx->mem, ctx->esp + 4u);
    if (ws_va < 0x00400000u || ws_va >= WW_HEAP_LIMIT) return false;
    uint32_t old_len = mem_rd32(ctx->mem, ws_va);
    if (old_len < 15u || old_len > 160u) return false;
    uint32_t old_buf = mem_rd32(ctx->mem, ws_va + 4u);
    if (old_buf < 0x00400000u || old_buf >= WW_HEAP_LIMIT) return false;

    // Fast scan for 'W' (0x0057) at offset >= 8 before doing any substring checks
    int match_pos = -1;
    bool cap_exit = false;
    for (uint32_t i = 8u; i + 7u <= old_len; i++) {
        if (mem_rd16(ctx->mem, old_buf + i * 2u) == (uint16_t)'W') {
            if (match_ascii_u16(ctx->mem, old_buf, i - 8u, "Exit to Windows", 15u)) {
                match_pos = (int)(i - 8u);
                cap_exit = true;
                break;
            }
            if (match_ascii_u16(ctx->mem, old_buf, i - 8u, "exit to Windows", 15u)) {
                match_pos = (int)(i - 8u);
                cap_exit = false;
                break;
            }
        }
    }
    if (match_pos < 0) return false;

    const char* rep = cap_exit ? "Exit Game" : "exit the game";
    const uint32_t rep_len = cap_exit ? 9u : 13u;
    uint16_t tmp[180];
    uint32_t out_n = 0;
    for (uint32_t i = 0; i < (uint32_t)match_pos; i++) {
        tmp[out_n++] = mem_rd16(ctx->mem, old_buf + i * 2u);
    }
    for (uint32_t i = 0; i < rep_len; i++) {
        tmp[out_n++] = (uint16_t)(uint8_t)rep[i];
    }
    for (uint32_t i = (uint32_t)match_pos + 15u; i < old_len; i++) {
        tmp[out_n++] = mem_rd16(ctx->mem, old_buf + i * 2u);
    }
    return call_with_temp_wstring(p, ctx, orig, tmp, out_n);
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
    if (va == 0x0043aa90u) {
        // TownMap::Update(dt) — runs on EVERY rendered town frame (including paused dt == 0 dialogs
        // so touch controls never flicker between conversation pages; never runs on splash/menu/world map)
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
        // UIText::SetText(const WString&) — Main Menu "Version 1.03 Encore - xnote12" + "Exit Game" rename
        if (mem_rd32(ctx->mem, ctx->esp) == 0x004056d7u && call_with_xnote12_suffix(p, ctx, orig)) {
            return true;
        }
        if (call_with_exit_rename(p, ctx, orig)) {
            return true;
        }
        orig(ctx);
        return true;
    }
    if (va == 0x004b9df0u) {
        // WString::operator=(const WString&) — Loading Screen "Version 1.03 Encore - xnote12" + "Exit Game" rename
        if (mem_rd32(ctx->mem, ctx->esp) == 0x0047ace0u && call_with_xnote12_suffix(p, ctx, orig)) {
            return true;
        }
        if (call_with_exit_rename(p, ctx, orig)) {
            return true;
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
