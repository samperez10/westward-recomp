#define _GNU_SOURCE
#include "ww_runtime.h"
#include "ww_images.h"
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef WW_ANDROID_APP
#include <android/log.h>
#define W32_LOG(...) __android_log_print(ANDROID_LOG_INFO, "WWWin32", __VA_ARGS__)
#else
#define W32_LOG(...) ((void)0)
#endif

static pthread_mutex_t g_msg_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

static void read_cstr(CpuContext* c, uint32_t va, char* out, size_t cap) {
    size_t i = 0;
    if (va) {
        while (i + 1 < cap) {
            uint8_t b = mem_rd8(c->mem, va + (uint32_t)i);
            if (!b) break;
            out[i++] = (char)b;
        }
    }
    out[i] = '\0';
}

static uint32_t write_cstr(CpuContext* c, uint32_t va, uint32_t cap, const char* s) {
    if (!va || !cap) return 0;
    uint32_t n = 0;
    while (s[n] && n + 1 < cap) {
        mem_wr8(c->mem, va + n, (uint8_t)s[n]);
        n++;
    }
    mem_wr8(c->mem, va + n, 0u);
    return n;
}

// ---------------- Timing ----------------
static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

uint64_t ww_now_us(WWProcess* p) {
    if (p->headless_fast && p->frame_count > 0) {
        return p->frame_count * 16667ull;
    }
    uint64_t now = atomic_load(&p->paused) ? p->pause_start_us : monotonic_us();
    uint64_t rel = (now > p->boot_us + p->paused_us) ? (now - p->boot_us - p->paused_us) : 0;
    return rel;
}

uint32_t ww_now_ms(WWProcess* p) {
    return (uint32_t)(ww_now_us(p) / 1000ull);
}

void ww_set_paused(WWProcess* p, bool paused) {
    bool prev = atomic_load(&p->paused);
    if (prev == paused) return;
    if (paused) {
        p->pause_start_us = monotonic_us();
        atomic_store(&p->paused, true);
    } else {
        uint64_t dt = monotonic_us() - p->pause_start_us;
        p->paused_us += dt;
        atomic_store(&p->paused, false);
    }
    ww_bass_set_paused(p, paused);
}

// ---------------- Guest Heap (power-of-2 freelist) ----------------
static uint32_t heap_bucket(uint32_t total) {
    uint32_t b = 4; // min 16 bytes
    uint32_t sz = 16;
    while (sz < total && b < 26) { sz <<= 1; b++; }
    return b;
}

uint32_t ww_heap_alloc(WWProcess* p, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 16;
    uint32_t total = bytes + 16u;
    uint32_t b = heap_bucket(total);
    uint32_t bsz = 1u << b;
    uint32_t hdr_va = 0;

    if (p->free_blocks[b]) {
        hdr_va = p->free_blocks[b];
        p->free_blocks[b] = mem_rd32(p->cpu.mem, hdr_va + 8u);
    } else {
        uint32_t aligned = (p->heap_next + 15u) & ~15u;
        if (aligned + bsz > WW_HEAP_LIMIT) return 0;
        hdr_va = aligned;
        p->heap_next = aligned + bsz;
    }
    mem_wr32(p->cpu.mem, hdr_va + 0u, b);
    mem_wr32(p->cpu.mem, hdr_va + 4u, bytes);
    mem_wr32(p->cpu.mem, hdr_va + 8u, 0x57574850u); // 'WWHP' live magic
    mem_wr32(p->cpu.mem, hdr_va + 12u, bsz);
    uint32_t user_va = hdr_va + 16u;
    if (zero) memset(p->cpu.mem + user_va, 0, bytes);
    return user_va;
}

uint32_t ww_heap_size(WWProcess* p, uint32_t ptr) {
    if (ptr < WW_HEAP_START + 16u || ptr >= WW_HEAP_LIMIT) return 0;
    uint32_t hdr_va = ptr - 16u;
    if (mem_rd32(p->cpu.mem, hdr_va + 8u) != 0x57574850u) return 0;
    return mem_rd32(p->cpu.mem, hdr_va + 4u);
}

bool ww_heap_free(WWProcess* p, uint32_t ptr) {
    if (!ptr) return true;
    if (ptr < WW_HEAP_START + 16u || ptr >= WW_HEAP_LIMIT) return true;
    uint32_t hdr_va = ptr - 16u;
    if (mem_rd32(p->cpu.mem, hdr_va + 8u) != 0x57574850u) return true;
    uint32_t b = mem_rd32(p->cpu.mem, hdr_va + 0u);
    if (b >= 27u) return true;
    mem_wr32(p->cpu.mem, hdr_va + 8u, p->free_blocks[b]);
    p->free_blocks[b] = hdr_va;
    return true;
}

uint32_t ww_heap_realloc(WWProcess* p, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return ww_heap_alloc(p, bytes, zero);
    if (bytes == 0) { ww_heap_free(p, ptr); return 0; }
    uint32_t old_sz = ww_heap_size(p, ptr);
    uint32_t hdr_va = ptr - 16u;
    if (ptr >= WW_HEAP_START + 16u && ptr < WW_HEAP_LIMIT &&
        mem_rd32(p->cpu.mem, hdr_va + 8u) == 0x57574850u) {
        uint32_t bsz = mem_rd32(p->cpu.mem, hdr_va + 12u);
        if (bytes + 16u <= bsz) {
            if (zero && bytes > old_sz) memset(p->cpu.mem + ptr + old_sz, 0, bytes - old_sz);
            mem_wr32(p->cpu.mem, hdr_va + 4u, bytes);
            return ptr;
        }
    }
    uint32_t np = ww_heap_alloc(p, bytes, zero);
    if (!np) return 0;
    uint32_t copy_n = old_sz < bytes ? old_sz : bytes;
    if (copy_n) memcpy(p->cpu.mem + np, p->cpu.mem + ptr, copy_n);
    ww_heap_free(p, ptr);
    return np;
}

// ---------------- Dynamic Thunks ----------------
uint32_t ww_register_thunk(WWProcess* p, const char* dll, const char* name) {
    for (uint32_t i = 0; i < p->thunk_count; i++) {
        if (strcasecmp(p->thunks[i].dll, dll) == 0 && strcmp(p->thunks[i].name, name) == 0) {
            return WW_THUNK_BASE + i * 16u;
        }
    }
    if (p->thunk_count >= WW_MAX_THUNKS) return 0;
    uint32_t idx = p->thunk_count++;
    snprintf(p->thunks[idx].dll, sizeof(p->thunks[idx].dll), "%s", dll);
    snprintf(p->thunks[idx].name, sizeof(p->thunks[idx].name), "%s", name);
    return WW_THUNK_BASE + idx * 16u;
}

bool ww_dispatch_external(WWProcess* p, uint32_t va) {
    if (va >= WW_THUNK_BASE && va < WW_THUNK_BASE + p->thunk_count * 16u) {
        uint32_t idx = (va - WW_THUNK_BASE) / 16u;
        recomp_import_call(&p->cpu, va, p->thunks[idx].dll, p->thunks[idx].name);
        return true;
    }
    return false;
}

// ---------------- Message Queue & Input Injection ----------------
void ww_post_msg(WWProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_msg_lock);
    if (p->msg_count < WW_MSG_QUEUE_CAP) {
        WWWinMsg* m = &p->msg_q[p->msg_tail];
        m->hwnd = hwnd ? hwnd : p->main_hwnd;
        m->msg = msg;
        m->wparam = wp;
        m->lparam = lp;
        m->time_ms = ww_now_ms(p);
        m->pt_x = p->mouse_x;
        m->pt_y = p->mouse_y;
        p->msg_tail = (p->msg_tail + 1u) % WW_MSG_QUEUE_CAP;
        p->msg_count++;
    }
    pthread_mutex_unlock(&g_msg_lock);
}

bool ww_peek_msg(WWProcess* p, WWWinMsg* out, bool remove) {
    bool ok = false;
    pthread_mutex_lock(&g_msg_lock);
    if (p->msg_count > 0) {
        *out = p->msg_q[p->msg_head];
        if (remove) {
            p->msg_head = (p->msg_head + 1u) % WW_MSG_QUEUE_CAP;
            p->msg_count--;
        }
        ok = true;
    }
    pthread_mutex_unlock(&g_msg_lock);
    return ok;
}

void ww_call_guest_stdcall4(WWProcess* p, uint32_t fn_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    CpuContext* c = &p->cpu;
    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
    uint32_t saved_esp = c->esp;
    push32(c, a3);
    push32(c, a2);
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x7EFFFF02u);
    recomp_dispatch(c, fn_va);
    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
    c->esp = saved_esp;
}

void ww_pump_messages(WWProcess* p) {
    // Direct 360-degree analog camera pan for Android Compass Pad:
    // Updates [cam+0x30/0x34] directly with Westward's exact modal/bounds guards without
    // writing [cam+0x84..0x87], so sub_435950 NEVER overrides the cursor with scroll arrows!
    int pad_dx = atomic_load(&p->cam_pad_dx);
    int pad_dy = atomic_load(&p->cam_pad_dy);
    uint64_t now_us = ww_now_us(p);
    if (pad_dx != 0 || pad_dy != 0) {
        bool in_gameplay = (p->last_gameplay_frame > 0 && (p->frame_count - p->last_gameplay_frame) <= 4u);
        uint32_t cam = in_gameplay ? mem_rd32(p->cpu.mem, 0x00524378u) : 0u;
        if (cam >= 0x00400000u && cam < WW_HEAP_LIMIT) {
            uint32_t app_st = mem_rd32(p->cpu.mem, 0x00524384u);
            uint32_t tut = mem_rd32(p->cpu.mem, 0x0052433cu);
            bool tut_allow = (tut >= 0x00400000u && tut < WW_HEAP_LIMIT && mem_rd8(p->cpu.mem, tut + 0x1du) != 0);
            bool modal_blocked = (app_st >= 0x00400000u && app_st < WW_HEAP_LIMIT &&
                                  mem_rd8(p->cpu.mem, app_st + 0x1adu) != 0 && !tut_allow);
            uint32_t tile_sz = mem_rd32(p->cpu.mem, cam + 0x0cu);
            uint32_t tiles_x = mem_rd32(p->cpu.mem, cam + 0x10u);
            uint32_t tiles_y = mem_rd32(p->cpu.mem, cam + 0x14u);
            float view_w = mem_rd_f32(p->cpu.mem, cam + 0x38u);
            float view_h = mem_rd_f32(p->cpu.mem, cam + 0x3cu);
            if (!modal_blocked && tile_sz > 0u && tiles_x > 0u && tiles_y > 0u && view_w > 0.0f && view_h > 0.0f) {
                float dt = 0.01667f;
                if (p->last_cam_pan_us > 0 && now_us > p->last_cam_pan_us) {
                    dt = (float)(now_us - p->last_cam_pan_us) * 1e-6f;
                    if (dt < 0.004f) dt = 0.004f;
                    if (dt > 0.050f) dt = 0.050f;
                }
                float speed = mem_rd_f32(p->cpu.mem, cam + 0x40u);
                if (speed < 60.0f || speed > 3000.0f) speed = 420.0f;
                if (mem_rd8(p->cpu.mem, cam + 0xccu) != 0) {
                    mem_wr8(p->cpu.mem, cam + 0xccu, 0u); // Cancel active camera follow
                }
                float cx = mem_rd_f32(p->cpu.mem, cam + 0x30u) + ((float)pad_dx * 0.001f) * speed * dt;
                float cy = mem_rd_f32(p->cpu.mem, cam + 0x34u) + ((float)pad_dy * 0.001f) * speed * dt;
                float max_x = (float)(tiles_x * tile_sz) - view_w - 1.0f;
                float max_y = (float)(tiles_y * tile_sz) - view_h - 1.0f;
                if (max_x < 0.0f) max_x = 0.0f;
                if (max_y < 0.0f) max_y = 0.0f;
                if (cx < 0.0f) cx = 0.0f;
                if (cx > max_x) cx = max_x;
                if (cy < 0.0f) cy = 0.0f;
                if (cy > max_y) cy = max_y;
                mem_wr_f32(p->cpu.mem, cam + 0x30u, cx);
                mem_wr_f32(p->cpu.mem, cam + 0x34u, cy);
                mem_wr16(p->cpu.mem, cam + 0x26u, (uint16_t)(int16_t)cx);
                mem_wr16(p->cpu.mem, cam + 0x28u, (uint16_t)(int16_t)cy);
                mem_wr8(p->cpu.mem, cam + 0x88u, 1u);
            }
        }
        p->last_cam_pan_us = now_us;
    } else {
        p->last_cam_pan_us = 0;
    }
    if (p->order_shift_frames > 0) {
        p->order_shift_frames--;
        if (p->order_shift_frames == 0) {
            uint32_t st = mem_rd32(p->cpu.mem, 0x00524384u);
            if (st >= 0x00400000u && st < WW_HEAP_LIMIT) {
                mem_wr8(p->cpu.mem, st + 0x98u, p->shift_down ? 1u : 0u);
            }
        }
    }
    if (!p->wndproc_va) return;
    WWWinMsg m;
    int budget = 32;
    while (budget-- > 0 && ww_peek_msg(p, &m, true)) {
        if (m.msg == 0x0012u) { // WM_QUIT
            atomic_store(&p->quit_requested, true);
            if (p->app_this_va) mem_wr32(p->cpu.mem, p->app_this_va + 0x24u, 1u);
            break;
        }
        if (m.msg == 0x0201u || m.msg == 0x0204u) {
            // Sync BoomtownApp mouse coordinates from lParam AND invalidate UIManager's
            // cached prev_mouse_x (+0x58) so UIPanel::OnMouseMove always hit-tests the
            // tapped button on this exact frame (even with zero pre-hover or repeated
            // taps at the exact same pixel!).
            int32_t mx = (int16_t)(m.lparam & 0xFFFFu);
            int32_t my = (int16_t)((m.lparam >> 16) & 0xFFFFu);
            uint32_t app = mem_rd32(p->cpu.mem, 0x00524300u);
            if (app >= 0x00400000u && app < WW_HEAP_LIMIT) {
                mem_wr32(p->cpu.mem, app + 0x00000088u, (uint32_t)mx);
                mem_wr32(p->cpu.mem, app + 0x0000008cu, (uint32_t)my);
                mem_wr32(p->cpu.mem, app + 0x00000218u, (uint32_t)mx);
                mem_wr32(p->cpu.mem, app + 0x0000021cu, (uint32_t)my);
            }
            uint32_t uimgr = mem_rd32(p->cpu.mem, 0x00524354u);
            if (uimgr >= 0x00400000u && uimgr < WW_HEAP_LIMIT) {
                mem_wr32(p->cpu.mem, uimgr + 0x00000058u, 0x7FFFFFFFu);
            }
        }
        // Westward evaluates [0x524384]+0x98 (shift_held) later in the game update tick
        // (sub_44436b), NOT inside WndProc! Keep it asserted for 3 frames so both the
        // press tick and release tick see Shift held for remote Move-Here orders.
        if ((m.msg == 0x0201u || m.msg == 0x0202u || m.msg == 0x0204u || m.msg == 0x0205u) &&
            (m.wparam & 0x04u) != 0) {
            uint32_t st = mem_rd32(p->cpu.mem, 0x00524384u);
            if (st >= 0x00400000u && st < WW_HEAP_LIMIT) {
                mem_wr8(p->cpu.mem, st + 0x98u, 1u);
                p->order_shift_frames = 3;
            }
        }
        ww_call_guest_stdcall4(p, p->wndproc_va, m.hwnd, m.msg, m.wparam, m.lparam);
        // Pace button-down across frame boundaries so a fast touch tap (DOWN + UP
        // within a single 16 ms frame) always executes at least 1 full game frame
        // with the button pressed before delivering the matching UP event!
        if (m.msg == 0x0201u || m.msg == 0x0204u) {
            break;
        }
    }
}

static inline uint32_t pack_lparam_xy(int32_t x, int32_t y) {
    return ((uint32_t)(uint16_t)(int16_t)x) | (((uint32_t)(uint16_t)(int16_t)y) << 16);
}

void ww_inject_mouse_move(WWProcess* p, int32_t gx, int32_t gy, bool touching) {
    if (gx < 0) gx = 0;
    if (gx >= WW_SCREEN_W) gx = WW_SCREEN_W - 1;
    if (gy < 0) gy = 0;
    if (gy >= WW_SCREEN_H) gy = WW_SCREEN_H - 1;
    p->mouse_x = gx;
    p->mouse_y = gy;
    p->touch_down = touching;
    ww_post_msg(p, p->main_hwnd, 0x0200u, p->mouse_buttons, pack_lparam_xy(gx, gy));
}

void ww_inject_mouse_button(WWProcess* p, int btn, bool down, int32_t gx, int32_t gy, bool shift) {
    if (gx < 0) gx = 0;
    if (gx >= WW_SCREEN_W) gx = WW_SCREEN_W - 1;
    if (gy < 0) gy = 0;
    if (gy >= WW_SCREEN_H) gy = WW_SCREEN_H - 1;
    p->mouse_x = gx;
    p->mouse_y = gy;
    p->touch_down = down;
    if (shift) p->mouse_buttons |= 0x04u;
    else p->mouse_buttons &= ~0x04u;
    uint32_t msg = 0;
    if (btn == 1) {
        if (down) p->mouse_buttons |= 0x01u; else p->mouse_buttons &= ~0x01u;
        msg = down ? 0x0201u : 0x0202u;
    } else if (btn == 2) {
        if (down) p->mouse_buttons |= 0x02u; else p->mouse_buttons &= ~0x02u;
        msg = down ? 0x0204u : 0x0205u;
    }
    if (msg) ww_post_msg(p, p->main_hwnd, msg, p->mouse_buttons, pack_lparam_xy(gx, gy));
    if (!down && !p->shift_down) p->mouse_buttons &= ~0x04u;
}

void ww_inject_mouse_wheel(WWProcess* p, int32_t delta, int32_t gx, int32_t gy) {
    uint32_t wp = ((uint32_t)(uint16_t)(int16_t)delta << 16) | (p->mouse_buttons & 0xFFFFu);
    ww_post_msg(p, p->main_hwnd, 0x020Au, wp, pack_lparam_xy(gx, gy));
}

void ww_inject_key(WWProcess* p, uint32_t vk, bool down) {
    if (vk == 0x10u) p->shift_down = down;
    if (vk == 0x11u) p->ctrl_down = down;
    ww_post_msg(p, p->main_hwnd, down ? 0x0100u : 0x0101u, vk, down ? 1u : 0xC0000001u);
}

void ww_inject_char(WWProcess* p, uint16_t ch) {
    ww_post_msg(p, p->main_hwnd, 0x0102u, (uint32_t)ch, 1u);
}

void ww_set_camera_pad(WWProcess* p, uint8_t mask) {
    if (!p) return;
    int dx = ((mask & 2u) ? 1000 : 0) - ((mask & 1u) ? 1000 : 0);
    int dy = ((mask & 8u) ? 1000 : 0) - ((mask & 4u) ? 1000 : 0);
    if (dx != 0 && dy != 0) { dx = (dx * 707) / 1000; dy = (dy * 707) / 1000; }
    atomic_store(&p->cam_pad_dx, dx);
    atomic_store(&p->cam_pad_dy, dy);
}

void ww_set_camera_pad_vec(WWProcess* p, int16_t dx, int16_t dy) {
    if (!p) return;
    if (dx < -1000) dx = -1000;
    if (dx >  1000) dx =  1000;
    if (dy < -1000) dy = -1000;
    if (dy >  1000) dy =  1000;
    atomic_store(&p->cam_pad_dx, (int)dx);
    atomic_store(&p->cam_pad_dy, (int)dy);
}

void ww_set_hw_mouse(WWProcess* p, bool active) {
    if (p) p->hw_mouse_active = active;
}

void ww_request_quit(WWProcess* p) {
    atomic_store(&p->quit_requested, true);
    ww_post_msg(p, p->main_hwnd, 0x0012u, 0u, 0u);
}

// ---------------- Process Init / WWIM Sparse Image Loader / Run ----------------
static bool protect_rw(uint8_t* arena, uint32_t va, uint32_t size) {
    uint32_t p0 = va & ~4095u;
    uint32_t p1 = (va + size + 4095u) & ~4095u;
    return mprotect(arena + p0, p1 - p0, PROT_READ | PROT_WRITE) == 0;
}

bool ww_process_init(WWProcess* p, uint8_t* arena, const char* assets_dir, const char* save_dir, void* android_asset_mgr) {
    memset(p, 0, sizeof(*p));
    p->cpu.mem = arena;
    p->cpu.fpu_cw = 0x027Fu;
    p->cpu.teb_self = WW_TEB_VA;
    p->boot_us = monotonic_us();
    if (assets_dir) snprintf(p->assets_dir, sizeof(p->assets_dir), "%s", assets_dir);
    if (save_dir) snprintf(p->save_dir, sizeof(p->save_dir), "%s", save_dir);
    strcpy(p->cur_dir, "C:\\Westward");
    p->android_asset_mgr = android_asset_mgr;
    p->heap_next = WW_HEAP_START;
    p->main_hwnd = WW_MAIN_HWND;
    p->mouse_x = WW_SCREEN_W / 2;
    p->mouse_y = WW_SCREEN_H / 2;
    p->cursor_visible = true;

    // Commit stack, TEB, heap arena
    if (!protect_rw(arena, WW_STACK_BASE, WW_STACK_SIZE)) return false;
    if (!protect_rw(arena, WW_TEB_VA, 0x10000u)) return false;
    if (!protect_rw(arena, WW_HEAP_START, WW_HEAP_LIMIT - WW_HEAP_START)) return false;

    // Initialize minimal Win32 TIB at WW_TEB_VA
    mem_wr32(arena, WW_TEB_VA + 0x00u, 0xFFFFFFFFu); // SEH chain end
    mem_wr32(arena, WW_TEB_VA + 0x04u, WW_STACK_TOP);
    mem_wr32(arena, WW_TEB_VA + 0x08u, WW_STACK_BASE);
    mem_wr32(arena, WW_TEB_VA + 0x18u, WW_TEB_VA);   // Self pointer
    mem_wr32(arena, WW_TEB_VA + 0x20u, 0x1000u);     // PID
    mem_wr32(arena, WW_TEB_VA + 0x24u, 0x1004u);     // TID
    p->cpu.fs0 = 0xFFFFFFFFu;
    p->cpu.esp = WW_STACK_TOP;

    ww_vfs_init(p);
    ww_gdi_init(p);
    ww_gapidraw_init(p);
    ww_bass_init(p);
    ww_zlib_init(p);
    return true;
}

bool ww_process_load_image(WWProcess* p, const void* image_data, size_t image_size) {
    const uint8_t* b = (const uint8_t*)image_data;
    if (!b || image_size < 16) return false;
    if (memcmp(b, "WWIM", 4) == 0) {
        uint32_t base, size_of_image, num_secs;
        memcpy(&base, b + 4, 4);
        memcpy(&size_of_image, b + 8, 4);
        memcpy(&num_secs, b + 12, 4);
        if (16u + num_secs * 20u > image_size) return false;
        for (uint32_t i = 0; i < num_secs; i++) {
            uint32_t rva, vsize, foff, fsize, chars;
            const uint8_t* ent = b + 16u + i * 20u;
            memcpy(&rva, ent + 0, 4);
            memcpy(&vsize, ent + 4, 4);
            memcpy(&foff, ent + 8, 4);
            memcpy(&fsize, ent + 12, 4);
            memcpy(&chars, ent + 16, 4);
            (void)chars;
            if ((size_t)foff + fsize > image_size) return false;
            uint32_t va = base + rva;
            uint32_t map_sz = vsize > fsize ? vsize : fsize;
            if (!protect_rw(p->cpu.mem, va, map_sz)) return false;
            memset(p->cpu.mem + va, 0, map_sz);
            if (fsize) memcpy(p->cpu.mem + va, b + foff, fsize);
        }
        // Also commit small RW guard page for any residual SecuROM counter page 0x00E06000..0x00E09000
        protect_rw(p->cpu.mem, 0x00E06000u, 0x4000u);
        return true;
    }
    // Flat fallback
    if (!protect_rw(p->cpu.mem, WW_EXE_IMAGE_BASE, (uint32_t)image_size)) return false;
    memcpy(p->cpu.mem + WW_EXE_IMAGE_BASE, b, image_size);
    return true;
}

int ww_process_run(WWProcess* p) {
    p->exit_jb_valid = true;
    if (setjmp(p->exit_jb) == 0) {
        push32(&p->cpu, 0x7EFFFF00u);
        recomp_dispatch(&p->cpu, WW_EXE_ENTRY);
    }
    p->exit_jb_valid = false;
    return p->exit_code;
}

void ww_process_shutdown(WWProcess* p) {
    for (int i = 0; i < WW_MAX_FILES; i++) {
        if (p->files[i].used && p->files[i].fp) {
            fclose(p->files[i].fp);
            p->files[i].used = false;
        }
    }
    for (int i = 0; i < WW_MAX_FINDS; i++) {
        if (p->finds[i].used) {
            for (size_t k = 0; k < p->finds[i].count; k++) free(p->finds[i].names[k]);
            free(p->finds[i].names);
            free(p->finds[i].is_dirs);
            free(p->finds[i].sizes);
            p->finds[i].used = false;
        }
    }
    ww_zlib_shutdown(p);
    ww_bass_shutdown(p);
    ww_gapidraw_shutdown(p);
    ww_gdi_shutdown(p);
    ww_vfs_shutdown(p);
}

// ---------------- File & Find Handle Helpers ----------------
static uint32_t alloc_file(WWProcess* p, FILE* fp, const char* path, bool writable) {
    for (int i = 1; i < WW_MAX_FILES; i++) {
        if (!p->files[i].used) {
            p->files[i].used = true;
            p->files[i].fp = fp;
            p->files[i].writable = writable;
            snprintf(p->files[i].path, sizeof(p->files[i].path), "%s", path);
            return 0x00040000u + (uint32_t)i;
        }
    }
    return 0xFFFFFFFFu;
}

static WWFileHandle* get_file(WWProcess* p, uint32_t h) {
    if (h <= 0x00040000u || h >= 0x00040000u + WW_MAX_FILES) return NULL;
    WWFileHandle* fh = &p->files[h - 0x00040000u];
    return fh->used ? fh : NULL;
}

static void fill_find_data(CpuContext* c, uint32_t fd_va, const char* name, bool is_dir, uint32_t sz) {
    memset(c->mem + fd_va, 0, 320);
    mem_wr32(c->mem, fd_va + 0u, is_dir ? 0x10u : 0x80u); // FILE_ATTRIBUTE_DIRECTORY / NORMAL
    mem_wr32(c->mem, fd_va + 32u, sz);                    // nFileSizeLow
    write_cstr(c, fd_va + 44u, 260u, name);               // cFileName
}

static void unix_time_to_filetime(time_t t, uint32_t* out_lo, uint32_t* out_hi) {
    uint64_t ft = ((uint64_t)t + 11644473600ull) * 10000000ull;
    *out_lo = (uint32_t)(ft & 0xFFFFFFFFu);
    *out_hi = (uint32_t)(ft >> 32);
}

// ---------------- Win32 Import Dispatch ----------------
bool ww_win32_call(WWProcess* p, const char* dll, const char* sym) {
    CpuContext* c = &p->cpu;
    if (!dll || !sym) return false;

    // ======== KERNEL32.DLL ========
    if (strcasecmp(dll, "KERNEL32.DLL") == 0) {
        if (!strcmp(sym, "GetProcessHeap")) { ret_stdcall(c, 0, 0x00010001u); return true; }
        if (!strcmp(sym, "HeapCreate")) { ret_stdcall(c, 3, 0x00010002u); return true; }
        if (!strcmp(sym, "HeapDestroy")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "HeapAlloc")) {
            uint32_t flags = arg_u32(c, 1), bytes = arg_u32(c, 2);
            ret_stdcall(c, 3, ww_heap_alloc(p, bytes, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapReAlloc")) {
            uint32_t flags = arg_u32(c, 1), ptr = arg_u32(c, 2), bytes = arg_u32(c, 3);
            if (flags & 0x10u) {
                // HEAP_REALLOC_IN_PLACE_ONLY: only succeed if it fits in current bucket
                uint32_t hdr_va = ptr - 16u;
                if (ptr >= WW_HEAP_START + 16u && ptr < WW_HEAP_LIMIT &&
                    mem_rd32(c->mem, hdr_va + 8u) == 0x57574850u) {
                    uint32_t old_sz = mem_rd32(c->mem, hdr_va + 4u);
                    uint32_t bsz = mem_rd32(c->mem, hdr_va + 12u);
                    if (bytes + 16u <= bsz) {
                        if ((flags & 8u) && bytes > old_sz) memset(c->mem + ptr + old_sz, 0, bytes - old_sz);
                        mem_wr32(c->mem, hdr_va + 4u, bytes);
                        ret_stdcall(c, 4, ptr);
                        return true;
                    }
                }
                ret_stdcall(c, 4, 0u);
                return true;
            }
            ret_stdcall(c, 4, ww_heap_realloc(p, ptr, bytes, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapFree")) {
            ret_stdcall(c, 3, ww_heap_free(p, arg_u32(c, 2)) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "HeapSize")) {
            ret_stdcall(c, 3, ww_heap_size(p, arg_u32(c, 2)));
            return true;
        }
        if (!strcmp(sym, "VirtualAlloc")) {
            uint32_t addr = arg_u32(c, 0), sz = arg_u32(c, 1);
            if (addr && addr >= WW_HEAP_START && addr < WW_HEAP_LIMIT) {
                ret_stdcall(c, 4, addr);
            } else {
                // 64KB-aligned allocation (MSVC CRT SBH expects 64KB VirtualAlloc alignment)
                uint32_t aligned = (p->heap_next + 0xFFFFu) & ~0xFFFFu;
                uint32_t alloc_sz = ((sz ? sz : 4096u) + 0xFFFFu) & ~0xFFFFu;
                if (aligned + alloc_sz <= WW_HEAP_LIMIT) {
                    p->heap_next = aligned + alloc_sz;
                    memset(c->mem + aligned, 0, alloc_sz);
                    ret_stdcall(c, 4, aligned);
                } else {
                    ret_stdcall(c, 4, 0u);
                }
            }
            return true;
        }
        if (!strcmp(sym, "VirtualFree")) {
            uint32_t addr = arg_u32(c, 0), ftype = arg_u32(c, 2);
            if (ftype & 0x8000u) ww_heap_free(p, addr);
            ret_stdcall(c, 3, 1u);
            return true;
        }

        // File I/O
        if (!strcmp(sym, "CreateFileA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            uint32_t access = arg_u32(c, 1), disp = arg_u32(c, 4);
            bool write = (access & 0x40000000u) != 0 || disp == 1u || disp == 2u || disp == 4u || disp == 5u;
            FILE* fp = NULL;
            if (write) {
                fp = ww_vfs_open_write(p, path, disp == 2u || disp == 5u, false);
            } else {
                fp = ww_vfs_open_read(p, path, NULL);
            }
            if (!fp) {
                c->last_error = 2u; // ERROR_FILE_NOT_FOUND
                ret_stdcall(c, 7, 0xFFFFFFFFu);
                return true;
            }
            uint32_t h = alloc_file(p, fp, path, write);
            ret_stdcall(c, 7, h);
            return true;
        }
        if (!strcmp(sym, "ReadFile")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            uint32_t buf_va = arg_u32(c, 1), nbytes = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (!fh) { ret_stdcall(c, 5, 0u); return true; }
            size_t got = nbytes ? fread(c->mem + buf_va, 1, nbytes, fh->fp) : 0;
            if (out_va) mem_wr32(c->mem, out_va, (uint32_t)got);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "WriteFile")) {
            uint32_t h = arg_u32(c, 0), buf_va = arg_u32(c, 1), nbytes = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) { // stdout / stderr
                if (nbytes) fwrite(c->mem + buf_va, 1, nbytes, stderr);
                if (out_va) mem_wr32(c->mem, out_va, nbytes);
                ret_stdcall(c, 5, 1u);
                return true;
            }
            WWFileHandle* fh = get_file(p, h);
            if (!fh) { ret_stdcall(c, 5, 0u); return true; }
            size_t put = nbytes ? fwrite(c->mem + buf_va, 1, nbytes, fh->fp) : 0;
            if (out_va) mem_wr32(c->mem, out_va, (uint32_t)put);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "SetFilePointer")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            int32_t dist = (int32_t)arg_u32(c, 1);
            uint32_t hi_va = arg_u32(c, 2), method = arg_u32(c, 3);
            if (!fh) { ret_stdcall(c, 4, 0xFFFFFFFFu); return true; }
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            if (fseek(fh->fp, (long)dist, whence) != 0) { ret_stdcall(c, 4, 0xFFFFFFFFu); return true; }
            long pos = ftell(fh->fp);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            ret_stdcall(c, 4, (uint32_t)pos);
            return true;
        }
        if (!strcmp(sym, "SetEndOfFile")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            if (fh && fh->fp) {
                fflush(fh->fp);
                int fd = fileno(fh->fp);
                if (fd >= 0) {
                    long pos = ftell(fh->fp);
                    if (pos >= 0) (void)ftruncate(fd, (off_t)pos);
                }
            }
            ret_stdcall(c, 1, fh ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "FlushFileBuffers")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            if (fh && fh->fp) fflush(fh->fp);
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "CloseHandle")) {
            uint32_t h = arg_u32(c, 0);
            WWFileHandle* fh = get_file(p, h);
            if (fh) {
                if (fh->fp) fclose(fh->fp);
                fh->fp = NULL;
                fh->used = false;
            } else if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
                p->events[h - 0x00060000u].used = false;
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetFileType")) {
            uint32_t h = arg_u32(c, 0);
            if (h == 0xFFFFFFF6u || h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) ret_stdcall(c, 1, 2u); // FILE_TYPE_CHAR
            else ret_stdcall(c, 1, 1u); // FILE_TYPE_DISK
            return true;
        }
        if (!strcmp(sym, "GetFileAttributesA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            if (!ww_vfs_exists(p, path, &is_dir)) {
                c->last_error = 2u;
                ret_stdcall(c, 1, 0xFFFFFFFFu);
            } else {
                ret_stdcall(c, 1, is_dir ? 0x10u : 0x80u);
            }
            return true;
        }
        if (!strcmp(sym, "SetFileAttributesA")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "CreateDirectoryA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            ret_stdcall(c, 2, ww_vfs_mkdir(p, path) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "RemoveDirectoryA") || !strcmp(sym, "DeleteFileA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            ret_stdcall(c, 1, ww_vfs_delete(p, path) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "MoveFileA")) {
            char s1[512], s2[512];
            read_cstr(c, arg_u32(c, 0), s1, sizeof(s1));
            read_cstr(c, arg_u32(c, 1), s2, sizeof(s2));
            ret_stdcall(c, 2, ww_vfs_move(p, s1, s2) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "CopyFileA")) {
            char s1[512], s2[512];
            read_cstr(c, arg_u32(c, 0), s1, sizeof(s1));
            read_cstr(c, arg_u32(c, 1), s2, sizeof(s2));
            ret_stdcall(c, 3, ww_vfs_copy(p, s1, s2) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "FindFirstFileA")) {
            char full[512];
            read_cstr(c, arg_u32(c, 0), full, sizeof(full));
            uint32_t fd_va = arg_u32(c, 1);
            char dir[512], pat[256];
            char* sep = strrchr(full, '\\');
            char* sep2 = strrchr(full, '/');
            if (sep2 && (!sep || sep2 > sep)) sep = sep2;
            if (sep) {
                size_t dl = (size_t)(sep - full);
                if (dl >= sizeof(dir)) dl = sizeof(dir) - 1;
                memcpy(dir, full, dl); dir[dl] = '\0';
                snprintf(pat, sizeof(pat), "%s", sep + 1);
            } else {
                dir[0] = '\0';
                snprintf(pat, sizeof(pat), "%s", full);
            }
            int slot = -1;
            for (int i = 1; i < WW_MAX_FINDS; i++) {
                if (!p->finds[i].used) { slot = i; break; }
            }
            if (slot < 0) { ret_stdcall(c, 2, 0xFFFFFFFFu); return true; }
            WWFindHandle* fh = &p->finds[slot];
            memset(fh, 0, sizeof(*fh));
            if (!ww_vfs_list_dir(p, dir, pat, fh) || fh->count == 0) {
                c->last_error = 2u;
                ret_stdcall(c, 2, 0xFFFFFFFFu);
                return true;
            }
            fh->used = true;
            fh->pos = 1;
            if (fd_va) fill_find_data(c, fd_va, fh->names[0], fh->is_dirs[0], fh->sizes[0]);
            ret_stdcall(c, 2, 0x00050000u + (uint32_t)slot);
            return true;
        }
        if (!strcmp(sym, "FindNextFileA")) {
            uint32_t h = arg_u32(c, 0), fd_va = arg_u32(c, 1);
            if (h <= 0x00050000u || h >= 0x00050000u + WW_MAX_FINDS) { ret_stdcall(c, 2, 0u); return true; }
            WWFindHandle* fh = &p->finds[h - 0x00050000u];
            if (!fh->used || fh->pos >= fh->count) {
                c->last_error = 18u; // ERROR_NO_MORE_FILES
                ret_stdcall(c, 2, 0u);
                return true;
            }
            size_t idx = fh->pos++;
            if (fd_va) fill_find_data(c, fd_va, fh->names[idx], fh->is_dirs[idx], fh->sizes[idx]);
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "FindClose")) {
            uint32_t h = arg_u32(c, 0);
            if (h > 0x00050000u && h < 0x00050000u + WW_MAX_FINDS) {
                WWFindHandle* fh = &p->finds[h - 0x00050000u];
                if (fh->used) {
                    for (size_t k = 0; k < fh->count; k++) free(fh->names[k]);
                    free(fh->names); free(fh->is_dirs); free(fh->sizes);
                    memset(fh, 0, sizeof(*fh));
                }
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetCurrentDirectoryA")) {
            uint32_t cap = arg_u32(c, 0), buf_va = arg_u32(c, 1);
            ret_stdcall(c, 2, write_cstr(c, buf_va, cap, p->cur_dir));
            return true;
        }
        if (!strcmp(sym, "SetCurrentDirectoryA")) {
            read_cstr(c, arg_u32(c, 0), p->cur_dir, sizeof(p->cur_dir));
            ret_stdcall(c, 1, 1u);
            return true;
        }

        // Timing & Clocks
        if (!strcmp(sym, "GetTickCount")) { ret_stdcall(c, 0, ww_now_ms(p)); return true; }
        if (!strcmp(sym, "QueryPerformanceFrequency")) {
            uint32_t out_va = arg_u32(c, 0);
            if (out_va) mem_wr64(c->mem, out_va, 1000000ull);
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "QueryPerformanceCounter")) {
            uint32_t out_va = arg_u32(c, 0);
            if (out_va) mem_wr64(c->mem, out_va, ww_now_us(p));
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "Sleep")) {
            uint32_t ms = arg_u32(c, 0);
            if (!p->headless_fast && ms > 0 && ms < 250) usleep(ms * 1000u);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetSystemTimeAsFileTime")) {
            uint32_t ft_va = arg_u32(c, 0);
            uint32_t lo, hi;
            unix_time_to_filetime(time(NULL), &lo, &hi);
            if (ft_va) { mem_wr32(c->mem, ft_va, lo); mem_wr32(c->mem, ft_va + 4u, hi); }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "FileTimeToLocalFileTime")) {
            uint32_t src = arg_u32(c, 0), dst = arg_u32(c, 1);
            if (src && dst) {
                mem_wr32(c->mem, dst, mem_rd32(c->mem, src));
                mem_wr32(c->mem, dst + 4u, mem_rd32(c->mem, src + 4u));
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "FileTimeToSystemTime")) {
            uint32_t src = arg_u32(c, 0), dst = arg_u32(c, 1);
            if (dst) {
                uint64_t ft = src ? mem_rd64(c->mem, src) : 0;
                time_t t = (ft > 116444736000000000ull) ? (time_t)((ft - 116444736000000000ull) / 10000000ull) : time(NULL);
                struct tm tm_v;
                localtime_r(&t, &tm_v);
                mem_wr16(c->mem, dst + 0u, (uint16_t)(tm_v.tm_year + 1900));
                mem_wr16(c->mem, dst + 2u, (uint16_t)(tm_v.tm_mon + 1));
                mem_wr16(c->mem, dst + 4u, (uint16_t)tm_v.tm_wday);
                mem_wr16(c->mem, dst + 6u, (uint16_t)tm_v.tm_mday);
                mem_wr16(c->mem, dst + 8u, (uint16_t)tm_v.tm_hour);
                mem_wr16(c->mem, dst + 10u, (uint16_t)tm_v.tm_min);
                mem_wr16(c->mem, dst + 12u, (uint16_t)tm_v.tm_sec);
                mem_wr16(c->mem, dst + 14u, 0u);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetTimeZoneInformation")) {
            uint32_t va = arg_u32(c, 0);
            if (va) memset(c->mem + va, 0, 172);
            ret_stdcall(c, 1, 0u);
            return true;
        }

        // Sync, Threads & Events (Cooperative Single-Thread Model!)
        if (!strcmp(sym, "InitializeCriticalSection") || !strcmp(sym, "EnterCriticalSection") ||
            !strcmp(sym, "LeaveCriticalSection") || !strcmp(sym, "DeleteCriticalSection")) {
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "InterlockedIncrement")) {
            uint32_t va = arg_u32(c, 0);
            uint32_t v = mem_rd32(c->mem, va) + 1u;
            mem_wr32(c->mem, va, v);
            ret_stdcall(c, 1, v);
            return true;
        }
        if (!strcmp(sym, "InterlockedDecrement")) {
            uint32_t va = arg_u32(c, 0);
            uint32_t v = mem_rd32(c->mem, va) - 1u;
            mem_wr32(c->mem, va, v);
            ret_stdcall(c, 1, v);
            return true;
        }
        if (!strcmp(sym, "InterlockedExchange")) {
            uint32_t va = arg_u32(c, 0), nv = arg_u32(c, 1);
            uint32_t ov = mem_rd32(c->mem, va);
            mem_wr32(c->mem, va, nv);
            ret_stdcall(c, 2, ov);
            return true;
        }
        if (!strcmp(sym, "CreateEventA")) {
            int slot = -1;
            for (int i = 1; i < WW_MAX_EVENTS; i++) {
                if (!p->events[i].used) { slot = i; break; }
            }
            if (slot < 0) { ret_stdcall(c, 4, 0u); return true; }
            p->events[slot].used = true;
            p->events[slot].manual_reset = arg_u32(c, 1) != 0;
            p->events[slot].signaled = arg_u32(c, 2) != 0;
            ret_stdcall(c, 4, 0x00060000u + (uint32_t)slot);
            return true;
        }
        if (!strcmp(sym, "SetEvent") || !strcmp(sym, "ResetEvent")) {
            uint32_t h = arg_u32(c, 0);
            if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
                p->events[h - 0x00060000u].signaled = !strcmp(sym, "SetEvent");
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "WaitForSingleObject")) {
            ret_stdcall(c, 2, 0u); // WAIT_OBJECT_0
            return true;
        }
        if (!strcmp(sym, "CreateThread")) {
            // Save render-thread entry + param; executed cooperatively when MsgWaitForMultipleObjects runs!
            p->render_thread_fn = arg_u32(c, 2);
            p->render_thread_arg = arg_u32(c, 3);
            p->app_this_va = p->render_thread_arg;
            uint32_t tid_va = arg_u32(c, 5);
            if (tid_va) mem_wr32(c->mem, tid_va, 0x1008u);
            fprintf(stderr, "[WW] CreateThread captured start=0x%08x arg=0x%08x\n",
                    p->render_thread_fn, p->render_thread_arg);
            ret_stdcall(c, 6, 0x00080001u);
            return true;
        }
        if (!strcmp(sym, "ResumeThread")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "ExitThread")) {
            // Render thread exits cleanly via _endthreadex -> ExitThread(0), followed by noreturn int3!
            atomic_store(&p->quit_requested, true);
            p->exited = true;
            p->exit_code = (int)arg_u32(c, 0);
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetExitCodeProcess")) {
            uint32_t out_va = arg_u32(c, 1);
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            ret_stdcall(c, 2, 1u);
            return true;
        }

        // TLS
        if (!strcmp(sym, "TlsAlloc")) {
            uint32_t idx = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < WW_MAX_TLS; i++) {
                if (!p->tls_used[i]) { p->tls_used[i] = true; p->tls_values[i] = 0; idx = i; break; }
            }
            ret_stdcall(c, 0, idx);
            return true;
        }
        if (!strcmp(sym, "TlsFree")) {
            uint32_t idx = arg_u32(c, 0);
            if (idx < WW_MAX_TLS) p->tls_used[idx] = false;
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "TlsGetValue")) {
            uint32_t idx = arg_u32(c, 0);
            ret_stdcall(c, 1, idx < WW_MAX_TLS ? p->tls_values[idx] : 0u);
            return true;
        }
        if (!strcmp(sym, "TlsSetValue")) {
            uint32_t idx = arg_u32(c, 0);
            if (idx < WW_MAX_TLS) p->tls_values[idx] = arg_u32(c, 1);
            ret_stdcall(c, 2, 1u);
            return true;
        }

        // Process / CRT / Locale / Codepage
        if (!strcmp(sym, "GetLastError")) { ret_stdcall(c, 0, c->last_error); return true; }
        if (!strcmp(sym, "SetLastError")) { c->last_error = arg_u32(c, 0); ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "GetCurrentProcessId")) { ret_stdcall(c, 0, 0x1000u); return true; }
        if (!strcmp(sym, "GetCurrentThreadId")) { ret_stdcall(c, 0, 0x1004u); return true; }
        if (!strcmp(sym, "GetCurrentProcess")) { ret_stdcall(c, 0, 0xFFFFFFFFu); return true; }
        if (!strcmp(sym, "IsDebuggerPresent")) { ret_stdcall(c, 0, 0u); return true; }
        if (!strcmp(sym, "SetUnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "UnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "OutputDebugStringA")) {
            char msg[256];
            read_cstr(c, arg_u32(c, 0), msg, sizeof(msg));
            W32_LOG("Debug: %s", msg);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "ExitProcess") || !strcmp(sym, "TerminateProcess")) {
            uint32_t code = !strcmp(sym, "ExitProcess") ? arg_u32(c, 0) : arg_u32(c, 1);
            atomic_store(&p->quit_requested, true);
            p->exited = true;
            p->exit_code = (int)code;
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
            ret_stdcall(c, !strcmp(sym, "ExitProcess") ? 1 : 2, 0u);
            return true;
        }
        if (!strcmp(sym, "GetModuleHandleA")) {
            uint32_t nm_va = arg_u32(c, 0);
            if (!nm_va) { ret_stdcall(c, 1, WW_EXE_IMAGE_BASE); return true; }
            char nm[128];
            read_cstr(c, nm_va, nm, sizeof(nm));
            if (strcasecmp(nm, "mscoree.dll") == 0 || strcasecmp(nm, "mscoree") == 0) ret_stdcall(c, 1, 0u);
            else if (strcasecmp(nm, "KERNEL32.DLL") == 0 || strcasecmp(nm, "kernel32") == 0) ret_stdcall(c, 1, 0x70000000u);
            else if (strcasecmp(nm, "USER32.DLL") == 0 || strcasecmp(nm, "user32") == 0) ret_stdcall(c, 1, 0x71000000u);
            else ret_stdcall(c, 1, WW_EXE_IMAGE_BASE);
            return true;
        }
        if (!strcmp(sym, "LoadLibraryA")) {
            char nm[128];
            read_cstr(c, arg_u32(c, 0), nm, sizeof(nm));
            if (strcasecmp(nm, "mscoree.dll") == 0 || strcasecmp(nm, "mscoree") == 0) ret_stdcall(c, 1, 0u);
            else if (strcasecmp(nm, "KERNEL32.DLL") == 0 || strcasecmp(nm, "kernel32") == 0) ret_stdcall(c, 1, 0x70000000u);
            else if (strcasecmp(nm, "USER32.DLL") == 0 || strcasecmp(nm, "user32") == 0) ret_stdcall(c, 1, 0x71000000u);
            else if (strcasecmp(nm, "SHELL32.DLL") == 0 || strcasecmp(nm, "shell32") == 0 ||
                     strcasecmp(nm, "SHFOLDER.DLL") == 0 || strcasecmp(nm, "shfolder") == 0) ret_stdcall(c, 1, 0x73000000u);
            else ret_stdcall(c, 1, 0x72000000u);
            return true;
        }
        if (!strcmp(sym, "GetProcAddress")) {
            uint32_t hmod = arg_u32(c, 0), nm_va = arg_u32(c, 1);
            char nm[128];
            read_cstr(c, nm_va, nm, sizeof(nm));
            const char* dname = (hmod == 0x71000000u) ? "USER32.dll"
                              : (hmod == 0x73000000u) ? "SHELL32.dll"
                              : "KERNEL32.DLL";
            // Return 0 for optional CRT / CLR / desktop-station procs
            if (!strcmp(nm, "FlsAlloc") || !strcmp(nm, "FlsGetValue") || !strcmp(nm, "FlsSetValue") ||
                !strcmp(nm, "FlsFree") || !strcmp(nm, "EncodePointer") || !strcmp(nm, "DecodePointer") ||
                !strcmp(nm, "InitializeCriticalSectionAndSpinCount") || !strcmp(nm, "IsProcessorFeaturePresent") ||
                !strcmp(nm, "CorExitProcess") || !strcmp(nm, "GetProcessWindowStation") ||
                !strcmp(nm, "GetUserObjectInformationA")) {
                ret_stdcall(c, 2, 0u);
                return true;
            }
            ret_stdcall(c, 2, ww_register_thunk(p, dname, nm));
            return true;
        }
        if (!strcmp(sym, "GetModuleFileNameA")) {
            uint32_t buf_va = arg_u32(c, 1), cap = arg_u32(c, 2);
            ret_stdcall(c, 3, write_cstr(c, buf_va, cap, "C:\\Westward\\Westward.exe"));
            return true;
        }
        if (!strcmp(sym, "GetCommandLineA")) {
            uint32_t va = WW_TEB_VA + 0x100u;
            write_cstr(c, va, 64u, "\"C:\\Westward\\Westward.exe\"");
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetStartupInfoA")) {
            uint32_t va = arg_u32(c, 0);
            if (va) { memset(c->mem + va, 0, 68); mem_wr32(c->mem, va, 68u); }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetVersionExA")) {
            uint32_t va = arg_u32(c, 0);
            if (va) {
                mem_wr32(c->mem, va + 4u, 5u); // Windows XP 5.1
                mem_wr32(c->mem, va + 8u, 1u);
                mem_wr32(c->mem, va + 12u, 2600u);
                mem_wr32(c->mem, va + 16u, 2u); // VER_PLATFORM_WIN32_NT
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStrings")) {
            uint32_t va = WW_TEB_VA + 0x200u;
            mem_wr16(c->mem, va, 0u);
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStringsW")) {
            uint32_t va = WW_TEB_VA + 0x220u;
            mem_wr32(c->mem, va, 0u);
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "FreeEnvironmentStringsA") || !strcmp(sym, "FreeEnvironmentStringsW")) {
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "SetEnvironmentVariableA")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "SetHandleCount")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "GetStdHandle")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "SetStdHandle")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "GetConsoleCP") || !strcmp(sym, "GetConsoleOutputCP") ||
            !strcmp(sym, "GetACP") || !strcmp(sym, "GetOEMCP")) {
            ret_stdcall(c, 0, 1252u);
            return true;
        }
        if (!strcmp(sym, "GetConsoleMode")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "WriteConsoleA") || !strcmp(sym, "WriteConsoleW")) {
            uint32_t n = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (out_va) mem_wr32(c->mem, out_va, n);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "IsValidCodePage")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "GetCPInfo")) {
            uint32_t va = arg_u32(c, 1);
            if (va) { memset(c->mem + va, 0, 20); mem_wr32(c->mem, va, 1u); mem_wr8(c->mem, va + 4u, '?'); }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "MultiByteToWideChar")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            if (src_len < 0) {
                src_len = 0;
                while (mem_rd8(c->mem, src_va + (uint32_t)src_len)) src_len++;
                src_len++;
            }
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 6, (uint32_t)src_len); return true; }
            int32_t n = src_len < dst_cap ? src_len : dst_cap;
            for (int32_t i = 0; i < n; i++) mem_wr16(c->mem, dst_va + (uint32_t)i * 2u, mem_rd8(c->mem, src_va + (uint32_t)i));
            ret_stdcall(c, 6, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "WideCharToMultiByte")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            if (src_len < 0) {
                src_len = 0;
                while (mem_rd16(c->mem, src_va + (uint32_t)src_len * 2u)) src_len++;
                src_len++;
            }
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 8, (uint32_t)src_len); return true; }
            int32_t n = src_len < dst_cap ? src_len : dst_cap;
            for (int32_t i = 0; i < n; i++) {
                uint16_t w = mem_rd16(c->mem, src_va + (uint32_t)i * 2u);
                mem_wr8(c->mem, dst_va + (uint32_t)i, w < 256 ? (uint8_t)w : (uint8_t)'?');
            }
            ret_stdcall(c, 8, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "GetStringTypeW") || !strcmp(sym, "GetStringTypeA")) {
            bool wide = !strcmp(sym, "GetStringTypeW");
            uint32_t src_va = arg_u32(c, wide ? 1u : 2u);
            int32_t len = (int32_t)arg_u32(c, wide ? 2u : 3u);
            uint32_t out_va = arg_u32(c, wide ? 3u : 4u);
            if (len < 0) len = 1;
            for (int32_t i = 0; i < len; i++) {
                int ch = wide ? (int)mem_rd16(c->mem, src_va + (uint32_t)i * 2u) : (int)mem_rd8(c->mem, src_va + (uint32_t)i);
                uint16_t f = 0;
                if (ch < 128) {
                    if (isupper(ch)) f |= 0x0001u | 0x0100u;
                    if (islower(ch)) f |= 0x0002u | 0x0100u;
                    if (isdigit(ch)) f |= 0x0004u;
                    if (isspace(ch)) f |= 0x0008u;
                    if (ispunct(ch)) f |= 0x0010u;
                    if (iscntrl(ch)) f |= 0x0020u;
                    if (ch == ' ' || ch == '\t') f |= 0x0040u;
                    if (isxdigit(ch)) f |= 0x0080u;
                }
                mem_wr16(c->mem, out_va + (uint32_t)i * 2u, f);
            }
            ret_stdcall(c, wide ? 4u : 5u, 1u);
            return true;
        }
        if (!strcmp(sym, "LCMapStringA") || !strcmp(sym, "LCMapStringW")) {
            bool wide = !strcmp(sym, "LCMapStringW");
            uint32_t flags = arg_u32(c, 1), src_va = arg_u32(c, 2);
            int32_t slen = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dcap = (int32_t)arg_u32(c, 5);
            if (slen < 0) {
                slen = 0;
                while (wide ? mem_rd16(c->mem, src_va + (uint32_t)slen * 2u) : mem_rd8(c->mem, src_va + (uint32_t)slen)) slen++;
                slen++;
            }
            if (dcap == 0 || !dst_va) { ret_stdcall(c, 6, (uint32_t)slen); return true; }
            int32_t n = slen < dcap ? slen : dcap;
            for (int32_t i = 0; i < n; i++) {
                int ch = wide ? (int)mem_rd16(c->mem, src_va + (uint32_t)i * 2u) : (int)mem_rd8(c->mem, src_va + (uint32_t)i);
                if (ch < 128) {
                    if (flags & 0x0100u) ch = tolower(ch);
                    if (flags & 0x0200u) ch = toupper(ch);
                }
                if (wide) mem_wr16(c->mem, dst_va + (uint32_t)i * 2u, (uint16_t)ch);
                else mem_wr8(c->mem, dst_va + (uint32_t)i, (uint8_t)ch);
            }
            ret_stdcall(c, 6, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "CompareStringA") || !strcmp(sym, "CompareStringW")) {
            bool wide = !strcmp(sym, "CompareStringW");
            bool nocase = (arg_u32(c, 1) & 1u) != 0;
            uint32_t s1 = arg_u32(c, 2), s2 = arg_u32(c, 4);
            int32_t l1 = (int32_t)arg_u32(c, 3), l2 = (int32_t)arg_u32(c, 5);
            int32_t i = 0, cmp = 0;
            while (true) {
                bool e1 = (l1 >= 0) ? (i >= l1) : ((wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : mem_rd8(c->mem, s1 + (uint32_t)i)) == 0);
                bool e2 = (l2 >= 0) ? (i >= l2) : ((wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : mem_rd8(c->mem, s2 + (uint32_t)i)) == 0);
                if (e1 && e2) break;
                if (e1) { cmp = -1; break; }
                if (e2) { cmp = 1; break; }
                int c1 = wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : mem_rd8(c->mem, s1 + (uint32_t)i);
                int c2 = wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : mem_rd8(c->mem, s2 + (uint32_t)i);
                if (nocase && c1 < 128 && c2 < 128) { c1 = tolower(c1); c2 = tolower(c2); }
                if (c1 != c2) { cmp = c1 < c2 ? -1 : 1; break; }
                i++;
            }
            ret_stdcall(c, 6, cmp < 0 ? 1u : (cmp > 0 ? 3u : 2u)); // CSTR_LESS_THAN / EQUAL / GREATER_THAN
            return true;
        }
        if (!strcmp(sym, "GetLocaleInfoA")) {
            uint32_t dst_va = arg_u32(c, 2), cap = arg_u32(c, 3);
            const char* val = "1252";
            if (cap == 0 || !dst_va) ret_stdcall(c, 4, (uint32_t)(strlen(val) + 1));
            else ret_stdcall(c, 4, write_cstr(c, dst_va, cap, val) + 1u);
            return true;
        }
        if (!strcmp(sym, "RaiseException")) {
            uint32_t code = arg_u32(c, 0);
            char msg[128];
            snprintf(msg, sizeof(msg), "Guest RaiseException(code=0x%08x)", code);
            recomp_unimplemented(c, 0, msg);
            return true;
        }
        if (!strcmp(sym, "RtlUnwind")) { ret_stdcall(c, 4, 0u); return true; }
    }

    // ======== USER32.dll ========
    if (strcasecmp(dll, "USER32.dll") == 0) {
        if (!strcmp(sym, "RegisterClassA")) {
            uint32_t wc_va = arg_u32(c, 0);
            if (wc_va) {
                p->wndproc_va = mem_rd32(c->mem, wc_va + 4u); // WNDCLASSA.lpfnWndProc
            }
            ret_stdcall(c, 1, 0xC001u);
            return true;
        }
        if (!strcmp(sym, "CreateWindowExA")) {
            uint32_t ex_style = arg_u32(c, 0);
            uint32_t style = arg_u32(c, 3);
            uint32_t lpparam = arg_u32(c, 11);
            p->wnd_ex_style = ex_style;
            p->wnd_style = style;
            p->main_hwnd = WW_MAIN_HWND;
            // Send WM_CREATE (0x0001) with CREATESTRUCTA containing lpCreateParams at +0!
            // CGapiApplication static WndProc (0x4C47A0) stores *(uint32_t*)lParam into [0x524488]!
            if (p->wndproc_va) {
                uint32_t cs_va = WW_TEB_VA + 0x500u;
                memset(c->mem + cs_va, 0, 48);
                mem_wr32(c->mem, cs_va + 0u, lpparam);
                ww_call_guest_stdcall4(p, p->wndproc_va, p->main_hwnd, 0x0001u, 0u, cs_va);
            }
            ret_stdcall(c, 12, p->main_hwnd);
            return true;
        }
        if (!strcmp(sym, "DestroyWindow")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "DefWindowProcA")) { ret_stdcall(c, 4, 0u); return true; }
        if (!strcmp(sym, "FindWindowA")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "GetSystemMetrics")) {
            uint32_t idx = arg_u32(c, 0);
            uint32_t val = 0;
            if (idx == 0u) val = WW_SCREEN_W;      // SM_CXSCREEN
            else if (idx == 1u) val = WW_SCREEN_H; // SM_CYSCREEN
            ret_stdcall(c, 1, val);
            return true;
        }
        if (!strcmp(sym, "GetWindowRect") || !strcmp(sym, "GetClientRect")) {
            uint32_t rc_va = arg_u32(c, 1);
            if (rc_va) {
                mem_wr32(c->mem, rc_va + 0u, 0u);
                mem_wr32(c->mem, rc_va + 4u, 0u);
                mem_wr32(c->mem, rc_va + 8u, WW_SCREEN_W);
                mem_wr32(c->mem, rc_va + 12u, WW_SCREEN_H);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetCursorPos")) {
            uint32_t pt_va = arg_u32(c, 0);
            if (pt_va) {
                int32_t x = p->mouse_x, y = p->mouse_y;
                if (p->touch_mode && !p->hw_mouse_active) {
                    if (!p->touch_down) {
                        // Park idle cursor away from screen borders on finger-up
                        // to cleanly suppress accidental PC edge-scrolling!
                        if (x < 24) x = 24;
                        if (x > WW_SCREEN_W - 25) x = WW_SCREEN_W - 25;
                        if (y < 24) y = 24;
                        if (y > WW_SCREEN_H - 25) y = WW_SCREEN_H - 25;
                    } else if (p->last_gameplay_frame > 0 && (p->frame_count - p->last_gameplay_frame) <= 4u) {
                        // HUD-aware vertical edge-scroll bands while dragging/pointing in town:
                        //   - Top band (y <= 46) sits cleanly below Android's status-bar swipe zone
                        //   - Bottom band (y = 394..434) sits just above Westward's bottom wooden HUD (y >= 435)
                        if (y <= 46) y = 2;
                        else if (y >= 394 && y <= 434) y = WW_SCREEN_H - 2;
                    }
                }
                mem_wr32(c->mem, pt_va + 0u, (uint32_t)x);
                mem_wr32(c->mem, pt_va + 4u, (uint32_t)y);
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetActiveWindow")) { ret_stdcall(c, 0, p->main_hwnd); return true; }
        if (!strcmp(sym, "GetLastActivePopup")) { ret_stdcall(c, 1, p->main_hwnd); return true; }
        if (!strcmp(sym, "ScreenToClient")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "SetCapture")) {
            uint32_t prev = p->capture_hwnd;
            p->capture_hwnd = arg_u32(c, 0);
            ret_stdcall(c, 1, prev);
            return true;
        }
        if (!strcmp(sym, "ReleaseCapture")) { p->capture_hwnd = 0; ret_stdcall(c, 0, 1u); return true; }
        if (!strcmp(sym, "TrackMouseEvent")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "ShowCursor")) {
            p->cursor_visible = arg_u32(c, 0) != 0;
            ret_stdcall(c, 1, p->cursor_visible ? 0u : 0xFFFFFFFFu);
            return true;
        }
        if (!strcmp(sym, "SetCursor")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "LoadCursorA") || !strcmp(sym, "LoadIconA")) { ret_stdcall(c, 2, 0x00031001u); return true; }
        if (!strcmp(sym, "GetDC")) {
            ret_stdcall(c, 1, ww_gdi_get_window_dc(p, arg_u32(c, 0)));
            return true;
        }
        if (!strcmp(sym, "ReleaseDC")) {
            ww_gdi_free_dc(p, arg_u32(c, 1));
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "SetWindowPos")) { ret_stdcall(c, 7, 1u); return true; }
        if (!strcmp(sym, "MoveWindow")) { ret_stdcall(c, 6, 1u); return true; }
        if (!strcmp(sym, "ShowWindow")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "BringWindowToTop") || !strcmp(sym, "SetForegroundWindow") ||
            !strcmp(sym, "UpdateWindow") || !strcmp(sym, "SetActiveWindow") || !strcmp(sym, "SetFocus")) {
            ret_stdcall(c, 1, p->main_hwnd);
            return true;
        }
        if (!strcmp(sym, "GetWindowLongA")) {
            int32_t idx = (int32_t)arg_u32(c, 1);
            uint32_t v = (idx == -16) ? p->wnd_style : ((idx == -20) ? p->wnd_ex_style : p->wnd_user_data);
            ret_stdcall(c, 2, v);
            return true;
        }
        if (!strcmp(sym, "SetWindowLongA")) {
            int32_t idx = (int32_t)arg_u32(c, 1);
            uint32_t nv = arg_u32(c, 2), ov = 0;
            if (idx == -16) { ov = p->wnd_style; p->wnd_style = nv; }
            else if (idx == -20) { ov = p->wnd_ex_style; p->wnd_ex_style = nv; }
            else { ov = p->wnd_user_data; p->wnd_user_data = nv; }
            ret_stdcall(c, 3, ov);
            return true;
        }
        if (!strcmp(sym, "SetClassLongA")) { ret_stdcall(c, 3, 0u); return true; }
        if (!strcmp(sym, "PostMessageA")) {
            ww_post_msg(p, arg_u32(c, 0), arg_u32(c, 1), arg_u32(c, 2), arg_u32(c, 3));
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "PostQuitMessage")) {
            ww_request_quit(p);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "PeekMessageA")) {
            uint32_t msg_va = arg_u32(c, 0);
            uint32_t flags = arg_u32(c, 4);
            WWWinMsg m;
            if (ww_peek_msg(p, &m, (flags & 1u) != 0)) {
                if (msg_va) {
                    mem_wr32(c->mem, msg_va + 0u, m.hwnd);
                    mem_wr32(c->mem, msg_va + 4u, m.msg);
                    mem_wr32(c->mem, msg_va + 8u, m.wparam);
                    mem_wr32(c->mem, msg_va + 12u, m.lparam);
                    mem_wr32(c->mem, msg_va + 16u, m.time_ms);
                    mem_wr32(c->mem, msg_va + 20u, (uint32_t)m.pt_x);
                    mem_wr32(c->mem, msg_va + 24u, (uint32_t)m.pt_y);
                }
                ret_stdcall(c, 5, 1u);
            } else {
                ret_stdcall(c, 5, 0u);
            }
            return true;
        }
        if (!strcmp(sym, "TranslateMessage")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "DispatchMessageA")) {
            uint32_t msg_va = arg_u32(c, 0);
            if (msg_va && p->wndproc_va) {
                uint32_t hwnd = mem_rd32(c->mem, msg_va + 0u);
                uint32_t msg  = mem_rd32(c->mem, msg_va + 4u);
                uint32_t wp   = mem_rd32(c->mem, msg_va + 8u);
                uint32_t lp   = mem_rd32(c->mem, msg_va + 12u);
                ww_call_guest_stdcall4(p, p->wndproc_va, hwnd, msg, wp, lp);
            }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "MsgWaitForMultipleObjects")) {
            // Cooperative single-thread render loop entry point!
            // CGapiApplication::Run reaches here right after CreateThread + ResumeThread.
            if (p->render_thread_fn && !p->cooperative_running && !atomic_load(&p->quit_requested)) {
                p->cooperative_running = true;
                uint32_t fn = p->render_thread_fn;
                uint32_t arg = p->render_thread_arg;
                uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
                uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
                uint32_t saved_esp = c->esp;
                push32(c, arg);
                push32(c, 0x7EFFFF03u);
                recomp_dispatch(c, fn);
                c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
                c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
                c->esp = saved_esp;
                p->cooperative_running = false;
                ret_stdcall(c, 5, 0u); // WAIT_OBJECT_0 -> CGapiApplication::Run exits cleanly!
                return true;
            }
            ret_stdcall(c, 5, 0u); // WAIT_OBJECT_0
            return true;
        }
        if (!strcmp(sym, "MessageBoxA")) {
            char text[512], cap[256];
            read_cstr(c, arg_u32(c, 1), text, sizeof(text));
            read_cstr(c, arg_u32(c, 2), cap, sizeof(cap));
            uint32_t flags = arg_u32(c, 3);
            fprintf(stderr, "[WW] MessageBoxA('%s', '%s', flags=0x%x)\n", cap, text, flags);
            int rc = (flags & 0x0Fu) == 4u ? 6 : 1; // IDYES(6) for MB_YESNO, else IDOK(1)
            if (p->on_messagebox) rc = p->on_messagebox(p->cb_user, cap, text, flags);
            ret_stdcall(c, 4, (uint32_t)rc);
            return true;
        }
    }

    // ======== SHELL32.dll ========
    if (strcasecmp(dll, "SHELL32.dll") == 0) {
        if (!strcmp(sym, "SHGetSpecialFolderPathA")) {
            uint32_t out_va = arg_u32(c, 1);
            write_cstr(c, out_va, 260u, "C:\\WestwardSave");
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "SHGetFolderPathA")) {
            uint32_t out_va = arg_u32(c, 4);
            write_cstr(c, out_va, 260u, "C:\\WestwardSave");
            ret_stdcall(c, 5, 0u); // S_OK
            return true;
        }
        if (!strcmp(sym, "ShellExecuteA")) {
            char file[256], params[256];
            read_cstr(c, arg_u32(c, 2), file, sizeof(file));
            read_cstr(c, arg_u32(c, 3), params, sizeof(params));
            if (p->on_open_help && (strcasestr(file, "help") || strcasestr(params, "help"))) {
                p->on_open_help(p->cb_user, params[0] ? params : file);
            }
            ret_stdcall(c, 6, 33u);
            return true;
        }
        if (!strcmp(sym, "ShellExecuteExA")) {
            uint32_t sei_va = arg_u32(c, 0);
            if (sei_va && p->on_open_help) {
                char file[256], params[256];
                read_cstr(c, mem_rd32(c->mem, sei_va + 0x10u), file, sizeof(file));
                read_cstr(c, mem_rd32(c->mem, sei_va + 0x14u), params, sizeof(params));
                if (strcasestr(file, "help") || strcasestr(params, "help")) {
                    p->on_open_help(p->cb_user, params[0] ? params : file);
                }
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
    }

    // ======== SHLWAPI.dll ========
    if (strcasecmp(dll, "SHLWAPI.dll") == 0) {
        if (!strcmp(sym, "PathIsDirectoryA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            bool ex = ww_vfs_exists(p, path, &is_dir);
            ret_stdcall(c, 1, (ex && is_dir) ? 16u : 0u);
            return true;
        }
        if (!strcmp(sym, "PathFileExistsA")) {
            char path[512];
            read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            ret_stdcall(c, 1, ww_vfs_exists(p, path, &is_dir) ? 1u : 0u);
            return true;
        }
    }

    // ======== ole32.dll ========
    if (strcasecmp(dll, "ole32.dll") == 0) {
        if (!strcmp(sym, "CoInitialize")) { ret_stdcall(c, 1, 0u); return true; }
    }

    return false;
}
