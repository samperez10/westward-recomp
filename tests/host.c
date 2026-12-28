#define _GNU_SOURCE
#include "ww_runtime.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static WWProcess* g_crash_proc = NULL;
static void on_crash_sig(int sig, siginfo_t* si, void* uctx) {
    (void)uctx;
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t base = g_crash_proc ? (uintptr_t)g_crash_proc->cpu.mem : 0;
    int64_t gva = (int64_t)(addr - base);
    fprintf(stderr, "\n[CRASH] sig=%d si_addr=%p arena=%p guest_va=0x%llx\n",
            sig, si->si_addr, (void*)base, (unsigned long long)gva);
    if (g_crash_proc) {
        CpuContext* c = &g_crash_proc->cpu;
        fprintf(stderr, "  eax=0x%08x ebx=0x%08x ecx=0x%08x edx=0x%08x\n", c->eax, c->ebx, c->ecx, c->edx);
        fprintf(stderr, "  esi=0x%08x edi=0x%08x ebp=0x%08x esp=0x%08x\n", c->esi, c->edi, c->ebp, c->esp);
        fprintf(stderr, "  frames=%llu heap_next=0x%08x\n",
                (unsigned long long)g_crash_proc->frame_count, g_crash_proc->heap_next);
        if (c->esp >= WW_STACK_BASE && c->esp < WW_STACK_TOP) {
            fprintf(stderr, "  stack top:");
            for (int i = 0; i < 64 && c->esp + i * 4 < WW_STACK_TOP; i++) {
                if (i && (i % 8) == 0) fprintf(stderr, "\n            ");
                fprintf(stderr, " 0x%08x", mem_rd32(c->mem, c->esp + (uint32_t)i * 4u));
            }
            fprintf(stderr, "\n");
            // Dump object at [esp+0x0c] if on heap
            uint32_t obj = mem_rd32(c->mem, c->esp + 0x0cu);
            if (obj >= WW_HEAP_START && obj + 64 < WW_HEAP_LIMIT) {
                fprintf(stderr, "  obj 0x%08x:", obj);
                for (int i = 0; i < 12; i++) fprintf(stderr, " %08x", mem_rd32(c->mem, obj + (uint32_t)i * 4u));
                fprintf(stderr, "\n  obj ascii: \"");
                for (int i = 0; i < 48; i++) {
                    uint8_t b = mem_rd8(c->mem, obj + (uint32_t)i);
                    fputc((b >= 32 && b < 127) ? b : '.', stderr);
                }
                fprintf(stderr, "\"\n");
            }
        }
    }
    fflush(stderr);
    _exit(128 + sig);
}

// Minimal uncompressed PNG writer (using zlib compress2) so host tests dump screenshots
// without needing stb_image_write.h!
#include <zlib.h>

static uint32_t crc32_chunk(const char type[4], const uint8_t* data, size_t len) {
    uint32_t c = (uint32_t)crc32(0L, Z_NULL, 0);
    c = (uint32_t)crc32(c, (const Bytef*)type, 4);
    if (len) c = (uint32_t)crc32(c, (const Bytef*)data, (uInt)len);
    return c;
}

static void write_be32(FILE* f, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    fwrite(b, 1, 4, f);
}

static void write_png_chunk(FILE* f, const char type[4], const uint8_t* data, size_t len) {
    write_be32(f, (uint32_t)len);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    write_be32(f, crc32_chunk(type, data, len));
}

static bool save_rgba_png(const char* path, const uint32_t* rgba, int w, int h) {
    size_t raw_sz = (size_t)h * (1u + (size_t)w * 4u);
    uint8_t* raw = (uint8_t*)malloc(raw_sz);
    if (!raw) return false;
    for (int y = 0; y < h; y++) {
        uint8_t* row = raw + (size_t)y * (1u + (size_t)w * 4u);
        row[0] = 0; // filter None
        memcpy(row + 1, rgba + (size_t)y * (size_t)w, (size_t)w * 4u);
    }
    uLongf zsz = compressBound((uLong)raw_sz);
    uint8_t* zbuf = (uint8_t*)malloc(zsz);
    if (!zbuf || compress2(zbuf, &zsz, raw, (uLong)raw_sz, 3) != Z_OK) {
        free(raw); free(zbuf); return false;
    }
    free(raw);
    FILE* f = fopen(path, "wb");
    if (!f) { free(zbuf); return false; }
    static const uint8_t sig[8] = {137,80,78,71,13,10,26,10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13] = {
        (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
        8, 6, 0, 0, 0
    };
    write_png_chunk(f, "IHDR", ihdr, 13);
    write_png_chunk(f, "IDAT", zbuf, zsz);
    write_png_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(zbuf);
    return true;
}

typedef struct {
    WWProcess* proc;
    const char* dump_dir;
    uint64_t t_first_frame_us;
    uint64_t t_last_frame_us;
    uint64_t nonblack_frames;
    bool click_new_game;
    bool touch_tap_mode;
} HostCtx;

static uint64_t host_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static void on_host_present(void* user, const uint32_t* rgba, int w, int h) {
    HostCtx* hc = (HostCtx*)user;
    uint64_t f = hc->proc->frame_count;
    uint64_t now = host_mono_us();
    if (f == 1) hc->t_first_frame_us = now;
    hc->t_last_frame_us = now;

    // Quick non-black check
    uint64_t sum = 0;
    for (int i = 0; i < w * h; i += 37) sum += (rgba[i] & 0x00FFFFFFu);
    if (sum > 0) hc->nonblack_frames++;

    if (hc->dump_dir && (f == 1950 || f == 2100 || f == 2200 || f == 2400 || f == 2600 || f == hc->proc->max_frames)) {
        char path[512];
        snprintf(path, sizeof(path), "%s/frame_%04llu.png", hc->dump_dir, (unsigned long long)f);
        save_rgba_png(path, rgba, w, h);
        fprintf(stderr, "[host] Saved %s (nonblack_sum=%llu)\n", path, (unsigned long long)sum);
    }

    // Optional scripted click test: Main Menu -> New Game -> World Map -> Camp Chippewa -> Tutorial -> Live Town
    if (hc->click_new_game) {
        // Click "New Game" (centered at x=400, y=318)
        if (f == 2000) ww_inject_mouse_move(hc->proc, 400, 318, true);
        if (f == 2010) ww_inject_mouse_button(hc->proc, 1, true, 400, 318, false);
        if (f == 2015) ww_inject_mouse_button(hc->proc, 1, false, 400, 318, false);
        // Click Camp Chippewa on World Map
        if (f == 2150) ww_inject_mouse_move(hc->proc, 670, 210, true);
        if (f == 2160) ww_inject_mouse_button(hc->proc, 1, true, 670, 210, false);
        if (f == 2165) ww_inject_mouse_button(hc->proc, 1, false, 670, 210, false);
        // Click "New Game" at bottom of World Map (360, 570)
        if (f == 2220) ww_inject_mouse_move(hc->proc, 360, 570, true);
        if (f == 2230) ww_inject_mouse_button(hc->proc, 1, true, 360, 570, false);
        if (f == 2235) ww_inject_mouse_button(hc->proc, 1, false, 360, 570, false);
        // Dismiss "Tutorial: Scene 1" dialog by clicking "Okay" (400, 365)
        if (f == 2450) ww_inject_mouse_move(hc->proc, 400, 365, true);
        if (f == 2460) ww_inject_mouse_button(hc->proc, 1, true, 400, 365, false);
        if (f == 2465) ww_inject_mouse_button(hc->proc, 1, false, 400, 365, false);
    }

    // Real Android touch-tap simulation: ZERO pre-hover, MOVE + DOWN + UP queued on the SAME frame!
    if (hc->touch_tap_mode) {
        if (f == 2000) {
            // Instant tap on Main Menu "New Game" (400, 318)
            ww_inject_mouse_move(hc->proc, 400, 318, true);
            ww_inject_mouse_button(hc->proc, 1, true, 400, 318, false);
            ww_inject_mouse_button(hc->proc, 1, false, 400, 318, false);
            ww_inject_mouse_move(hc->proc, 400, 318, false);
        }
        if (f == 2150) {
            // Instant tap on Camp Chippewa (670, 210)
            ww_inject_mouse_move(hc->proc, 670, 210, true);
            ww_inject_mouse_button(hc->proc, 1, true, 670, 210, false);
            ww_inject_mouse_button(hc->proc, 1, false, 670, 210, false);
            ww_inject_mouse_move(hc->proc, 670, 210, false);
        }
        if (f == 2220) {
            // Instant tap on World Map "New Game" (360, 570)
            ww_inject_mouse_move(hc->proc, 360, 570, true);
            ww_inject_mouse_button(hc->proc, 1, true, 360, 570, false);
            ww_inject_mouse_button(hc->proc, 1, false, 360, 570, false);
            ww_inject_mouse_move(hc->proc, 360, 570, false);
        }
        if (f == 2450) {
            // Instant tap on Tutorial: Scene 1 "Okay" (400, 365)
            ww_inject_mouse_move(hc->proc, 400, 365, true);
            ww_inject_mouse_button(hc->proc, 1, true, 400, 365, false);
            ww_inject_mouse_button(hc->proc, 1, false, 400, 365, false);
            ww_inject_mouse_move(hc->proc, 400, 365, false);
        }
        if (f == 2550) {
            // Back-to-back tap at the EXACT SAME PIXEL (400, 365) on Tutorial Teacher "Okay"!
            ww_inject_mouse_move(hc->proc, 400, 365, true);
            ww_inject_mouse_button(hc->proc, 1, true, 400, 365, false);
            ww_inject_mouse_button(hc->proc, 1, false, 400, 365, false);
            ww_inject_mouse_move(hc->proc, 400, 365, false);
        }
    }
}

int main(int argc, char** argv) {
    const char* assets_dir = ".";
    const char* image_path = "generated/exe/image.bin";
    const char* save_dir   = "./ww_saves";
    const char* dump_dir   = NULL;
    uint32_t max_frames = 90;
    bool click_new = false;
    bool touch_tap = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--assets") && i + 1 < argc) assets_dir = argv[++i];
        else if (!strcmp(argv[i], "--image") && i + 1 < argc) image_path = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_dir = argv[++i];
        else if (!strcmp(argv[i], "--dump-png") && i + 1 < argc) dump_dir = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--click-new")) click_new = true;
        else if (!strcmp(argv[i], "--touch-tap")) touch_tap = true;
    }

    if (dump_dir) mkdir(dump_dir, 0755);

    FILE* f = fopen(image_path, "rb");
    if (!f) { fprintf(stderr, "Cannot open %s\n", image_path); return 1; }
    fseek(f, 0, SEEK_END);
    size_t img_sz = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* img_buf = (uint8_t*)malloc(img_sz);
    if (!img_buf || fread(img_buf, 1, img_sz, f) != img_sz) { fprintf(stderr, "Read error\n"); return 1; }
    fclose(f);

    uint8_t* arena = (uint8_t*)mmap(NULL, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap 4GB arena"); return 1; }

    WWProcess* proc = (WWProcess*)calloc(1, sizeof(WWProcess));
    g_crash_proc = proc;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash_sig;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    if (getenv("WW_ALARM_SEC")) alarm((unsigned)atoi(getenv("WW_ALARM_SEC")));
    proc->headless_fast = true;
    if (!ww_process_init(proc, arena, assets_dir, save_dir, NULL)) {
        fprintf(stderr, "ww_process_init failed\n");
        return 1;
    }
    proc->headless_fast = true;
    proc->max_frames = max_frames;

    if (!ww_process_load_image(proc, img_buf, img_sz)) {
        fprintf(stderr, "ww_process_load_image failed\n");
        return 1;
    }
    free(img_buf);

    HostCtx hc = { proc, dump_dir, 0, 0, 0, click_new, touch_tap };
    proc->touch_mode = touch_tap;
    proc->on_present = on_host_present;
    proc->cb_user = &hc;

    fprintf(stderr, "[host] Booting Westward from OEP (max_frames=%u)...\n", max_frames);
    uint64_t t0 = host_mono_us();
    int rc = ww_process_run(proc);
    uint64_t t1 = host_mono_us();

    double total_ms = (double)(t1 - t0) / 1000.0;
    double render_ms = (hc.t_last_frame_us > hc.t_first_frame_us && proc->frame_count > 1)
        ? ((double)(hc.t_last_frame_us - hc.t_first_frame_us) / 1000.0) / (double)(proc->frame_count - 1)
        : 0.0;
    fprintf(stderr, "[host] Exit rc=%d frames=%llu nonblack=%llu total=%.1fms avg_frame=%.2fms (%.0f FPS)\n",
            rc, (unsigned long long)proc->frame_count, (unsigned long long)hc.nonblack_frames,
            total_ms, render_ms, render_ms > 0.01 ? (1000.0 / render_ms) : 0.0);

    bool pass = (rc == 0 && proc->frame_count >= max_frames && hc.nonblack_frames > 0);
    ww_process_shutdown(proc);
    free(proc);
    munmap(arena, 1ull << 32);
    return pass ? 0 : 1;
}
