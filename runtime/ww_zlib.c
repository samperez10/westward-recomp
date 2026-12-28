#define _GNU_SOURCE
#include "ww_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <zlib.h>

// Thin __cdecl wrapper for zlib1.dll (4 imports: gzopen, gzread, gzclose, gzerror).
// Routes through ww_vfs so both host filesystem and Android AAssetManager work seamlessly!

#define WW_MAX_GZ 32

typedef struct {
    bool used;
    gzFile gz;
    char tmp_path[256]; // Used when backed by a temporary file from AAssetManager
    bool is_tmp;
} WWGzSlot;

typedef struct {
    WWGzSlot slots[WW_MAX_GZ];
} WWZlibState;

static inline uint32_t cdecl_arg(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_cdecl(CpuContext* c, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u; // __cdecl: pop return address ONLY (caller cleans args!)
}

static void read_guest_cstr(CpuContext* c, uint32_t va, char* out, size_t cap) {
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

void ww_zlib_init(WWProcess* p) {
    p->zlib_state = calloc(1, sizeof(WWZlibState));
}

void ww_zlib_shutdown(WWProcess* p) {
    WWZlibState* z = (WWZlibState*)p->zlib_state;
    if (!z) return;
    for (int i = 0; i < WW_MAX_GZ; i++) {
        if (z->slots[i].used) {
            if (z->slots[i].gz) gzclose(z->slots[i].gz);
            if (z->slots[i].is_tmp && z->slots[i].tmp_path[0]) unlink(z->slots[i].tmp_path);
            z->slots[i].used = false;
        }
    }
    free(z);
    p->zlib_state = NULL;
}

bool ww_zlib_call(WWProcess* p, const char* dll, const char* sym) {
    if (!dll || strcasecmp(dll, "zlib1.dll") != 0) return false;
    WWZlibState* z = (WWZlibState*)p->zlib_state;
    CpuContext* c = &p->cpu;

    if (!strcmp(sym, "gzopen")) {
        char path[512], mode[32];
        read_guest_cstr(c, cdecl_arg(c, 0), path, sizeof(path));
        read_guest_cstr(c, cdecl_arg(c, 1), mode, sizeof(mode));

        int slot = -1;
        for (int i = 1; i < WW_MAX_GZ; i++) {
            if (!z->slots[i].used) { slot = i; break; }
        }
        if (slot < 0) { ret_cdecl(c, 0u); return true; }

        bool writing = (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL);
        gzFile gz = NULL;
        if (writing) {
            char host[1024];
            ww_vfs_resolve_writable(p, path, host, sizeof(host));
            // Ensure parent directory exists
            FILE* probe = ww_vfs_open_write(p, path, true, false);
            if (probe) fclose(probe);
            gz = gzopen(host, mode);
        } else {
            size_t sz = 0;
            FILE* f = ww_vfs_open_read(p, path, &sz);
            if (f) {
                int fd = fileno(f);
                if (fd >= 0) {
                    int dup_fd = dup(fd);
                    fclose(f);
                    if (dup_fd >= 0) gz = gzdopen(dup_fd, mode);
                } else {
                    // Android AAssetManager funopen FILE* -> stage into writable save_dir (Android has no /tmp!)
                    char tpath[512];
                    snprintf(tpath, sizeof(tpath), "%s/.ww_gz_%d.tmp",
                             p->save_dir[0] ? p->save_dir : ".", slot);
                    FILE* tf = fopen(tpath, "w+b");
                    if (tf) {
                        uint8_t buf[16384];
                        size_t n;
                        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, tf);
                        fflush(tf);
                        rewind(tf);
                        int dup_fd = dup(fileno(tf));
                        fclose(tf);
                        unlink(tpath); // Unlinked immediately; open dup_fd stays valid until gzclose!
                        if (dup_fd >= 0) gz = gzdopen(dup_fd, mode);
                    }
                    fclose(f);
                }
            }
        }
        if (!gz) { ret_cdecl(c, 0u); return true; }
        z->slots[slot].used = true;
        z->slots[slot].gz = gz;
        z->slots[slot].is_tmp = false;
        z->slots[slot].tmp_path[0] = '\0';
        ret_cdecl(c, 0x00070000u + (uint32_t)slot);
        return true;
    }

    if (!strcmp(sym, "gzread")) {
        uint32_t h = cdecl_arg(c, 0);
        uint32_t dst_va = cdecl_arg(c, 1);
        uint32_t len = cdecl_arg(c, 2);
        if (h <= 0x00070000u || h >= 0x00070000u + WW_MAX_GZ || !z->slots[h - 0x00070000u].used) {
            ret_cdecl(c, (uint32_t)-1);
            return true;
        }
        int n = gzread(z->slots[h - 0x00070000u].gz, c->mem + dst_va, len);
        ret_cdecl(c, (uint32_t)n);
        return true;
    }

    if (!strcmp(sym, "gzclose")) {
        uint32_t h = cdecl_arg(c, 0);
        if (h <= 0x00070000u || h >= 0x00070000u + WW_MAX_GZ || !z->slots[h - 0x00070000u].used) {
            ret_cdecl(c, 0u);
            return true;
        }
        WWGzSlot* s = &z->slots[h - 0x00070000u];
        int rc = s->gz ? gzclose(s->gz) : 0;
        if (s->is_tmp && s->tmp_path[0]) unlink(s->tmp_path);
        s->used = false;
        s->gz = NULL;
        ret_cdecl(c, (uint32_t)rc);
        return true;
    }

    if (!strcmp(sym, "gzerror")) {
        uint32_t h = cdecl_arg(c, 0);
        uint32_t errnum_va = cdecl_arg(c, 1);
        int errnum = 0;
        const char* msg = "";
        if (h > 0x00070000u && h < 0x00070000u + WW_MAX_GZ && z->slots[h - 0x00070000u].used) {
            msg = gzerror(z->slots[h - 0x00070000u].gz, &errnum);
        }
        if (errnum_va) mem_wr32(c->mem, errnum_va, (uint32_t)errnum);
        // Copy into small scratch area at WW_TEB_VA + 0x400
        uint32_t str_va = WW_TEB_VA + 0x400u;
        size_t l = strlen(msg);
        if (l > 120) l = 120;
        memcpy(c->mem + str_va, msg, l);
        c->mem[str_va + l] = 0;
        ret_cdecl(c, str_va);
        return true;
    }

    return false;
}
