#define _GNU_SOURCE
#include "ww_runtime.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef WW_ANDROID_APP
#include <android/asset_manager.h>
#include <android/log.h>
#define VFS_LOG(...) __android_log_print(ANDROID_LOG_INFO, "WWVfs", __VA_ARGS__)
#else
#define VFS_LOG(...) ((void)0)
#endif

static void vfs_mkdir_p(const char* path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* s = tmp + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(tmp, 0755);
            *s = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void str_to_lower(const char* src, char* dst, size_t cap) {
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

typedef struct {
    const uint8_t* buf;
    size_t size;
    size_t pos;
    bool owns_buf;
#ifdef WW_ANDROID_APP
    AAsset* owned_asset;
#endif
} WWMemCookie;

#if defined(__ANDROID__) || defined(__BIONIC__)
static int mem_read_fn(void* cookie, char* dst, int n) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    if (n <= 0 || mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    if ((size_t)n > avail) n = (int)avail;
    memcpy(dst, mc->buf + mc->pos, (size_t)n);
    mc->pos += (size_t)n;
    return n;
}
static fpos_t mem_seek_fn(void* cookie, fpos_t off, int whence) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    int64_t np = 0;
    if (whence == SEEK_SET) np = (int64_t)off;
    else if (whence == SEEK_CUR) np = (int64_t)mc->pos + (int64_t)off;
    else if (whence == SEEK_END) np = (int64_t)mc->size + (int64_t)off;
    else return -1;
    if (np < 0) np = 0;
    if ((size_t)np > mc->size) np = (int64_t)mc->size;
    mc->pos = (size_t)np;
    return (fpos_t)mc->pos;
}
static int mem_close_fn(void* cookie) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
#ifdef WW_ANDROID_APP
    if (mc->owned_asset) AAsset_close(mc->owned_asset);
#endif
    if (mc->owns_buf) free((void*)mc->buf);
    free(mc);
    return 0;
}
static FILE* vfs_open_mem_buf_ex(const uint8_t* buf, size_t size, bool owns_buf
#ifdef WW_ANDROID_APP
                                 , AAsset* owned_asset
#endif
) {
    WWMemCookie* mc = (WWMemCookie*)calloc(1, sizeof(WWMemCookie));
    if (!mc) {
#ifdef WW_ANDROID_APP
        if (owned_asset) AAsset_close(owned_asset);
#endif
        if (owns_buf) free((void*)buf);
        return NULL;
    }
    mc->buf = buf;
    mc->size = size;
    mc->owns_buf = owns_buf;
#ifdef WW_ANDROID_APP
    mc->owned_asset = owned_asset;
#endif
    FILE* f = funopen(mc, mem_read_fn, NULL, mem_seek_fn, mem_close_fn);
    if (!f) {
#ifdef WW_ANDROID_APP
        if (owned_asset) AAsset_close(owned_asset);
#endif
        if (owns_buf) free((void*)buf);
        free(mc);
    }
    return f;
}
#else
static ssize_t mem_read_fn(void* cookie, char* dst, size_t n) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    if (mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    if (n > avail) n = avail;
    memcpy(dst, mc->buf + mc->pos, n);
    mc->pos += n;
    return (ssize_t)n;
}
static int mem_seek_fn(void* cookie, off64_t* off, int whence) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    int64_t np = 0;
    if (whence == SEEK_SET) np = (int64_t)(*off);
    else if (whence == SEEK_CUR) np = (int64_t)mc->pos + (int64_t)(*off);
    else if (whence == SEEK_END) np = (int64_t)mc->size + (int64_t)(*off);
    else return -1;
    if (np < 0) np = 0;
    if ((size_t)np > mc->size) np = (int64_t)mc->size;
    mc->pos = (size_t)np;
    *off = (off64_t)mc->pos;
    return 0;
}
static int mem_close_fn(void* cookie) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    if (mc->owns_buf) free((void*)mc->buf);
    free(mc);
    return 0;
}
static FILE* vfs_open_mem_buf_ex(const uint8_t* buf, size_t size, bool owns_buf) {
    WWMemCookie* mc = (WWMemCookie*)calloc(1, sizeof(WWMemCookie));
    if (!mc) { if (owns_buf) free((void*)buf); return NULL; }
    mc->buf = buf;
    mc->size = size;
    mc->owns_buf = owns_buf;
    cookie_io_functions_t funcs = { mem_read_fn, NULL, mem_seek_fn, mem_close_fn };
    FILE* f = fopencookie(mc, "rb", funcs);
    if (!f) { if (owns_buf) free((void*)buf); free(mc); }
    return f;
}
#endif

typedef struct {
    char* key_lower;
    char* real_path;
    bool is_dir;
    uint32_t size;
} WWVfsEntry;

#ifdef WW_ANDROID_APP
#define WW_ASSET_CACHE_MAX 16
typedef struct {
    char path[512];
    AAsset* asset;
    const uint8_t* buf;
    size_t size;
    bool owns_buf;
} WWAssetCacheEntry;
#endif

typedef struct {
    WWVfsEntry* entries;
    size_t count;
    size_t cap;
#ifdef WW_ANDROID_APP
    WWAssetCacheEntry cache[WW_ASSET_CACHE_MAX];
    size_t cache_count;
#endif
} WWVfsIndex;

static void vfs_index_add(WWVfsIndex* idx, const char* rel, const char* real_path, bool is_dir, uint32_t size) {
    if (idx->count == idx->cap) {
        size_t ncap = idx->cap ? idx->cap * 2 : 256;
        idx->entries = (WWVfsEntry*)realloc(idx->entries, ncap * sizeof(WWVfsEntry));
        idx->cap = ncap;
    }
    char low[512];
    str_to_lower(rel, low, sizeof(low));
    idx->entries[idx->count].key_lower = strdup(low);
    idx->entries[idx->count].real_path = strdup(real_path);
    idx->entries[idx->count].is_dir = is_dir;
    idx->entries[idx->count].size = size;
    idx->count++;
}

static void vfs_scan_host_dir(WWVfsIndex* idx, const char* base_dir, const char* rel_prefix) {
    char dir_path[1024];
    if (rel_prefix[0]) snprintf(dir_path, sizeof(dir_path), "%s/%s", base_dir, rel_prefix);
    else snprintf(dir_path, sizeof(dir_path), "%s", base_dir);
    DIR* d = opendir(dir_path);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[1024], rel[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, de->d_name);
        else snprintf(rel, sizeof(rel), "%s", de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            vfs_index_add(idx, rel, full, true, 0);
            vfs_scan_host_dir(idx, base_dir, rel);
        } else {
            vfs_index_add(idx, rel, full, false, (uint32_t)st.st_size);
        }
    }
    closedir(d);
}

static int vfs_entry_cmp(const void* a, const void* b) {
    return strcmp(((const WWVfsEntry*)a)->key_lower, ((const WWVfsEntry*)b)->key_lower);
}

static const WWVfsEntry* vfs_find_entry(const WWVfsIndex* idx, const char* rel_lower) {
    if (!idx || !idx->count) return NULL;
    size_t lo = 0, hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(idx->entries[mid].key_lower, rel_lower);
        if (c == 0) return &idx->entries[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

// Normalize a Windows path from Westward into a clean relative key:
// - strips "C:\Westward\", "C:\WestwardSave\", "./", leading slashes
// - flags is_save if under C:\WestwardSave or Sandlot Games\Westward
static bool vfs_normalize_path(const WWProcess* p, const char* win_path, char* out_rel, size_t cap, bool* out_is_save) {
    *out_is_save = false;
    if (!win_path || !win_path[0]) { out_rel[0] = '\0'; return false; }

    char norm[1024];
    size_t j = 0;
    for (size_t i = 0; win_path[i] && j + 1 < sizeof(norm); i++) {
        char ch = win_path[i];
        if (ch == '\\') ch = '/';
        if (ch == '/' && j > 0 && norm[j - 1] == '/') continue;
        norm[j++] = ch;
    }
    norm[j] = '\0';

    const char* s = norm;
    // Strip drive prefix like "C:/"
    if (isalpha((unsigned char)s[0]) && s[1] == ':') {
        s += 2;
        if (*s == '/') s++;
    }
    // Check save root prefixes
    if (strncasecmp(s, "WestwardSave/", 13) == 0) {
        *out_is_save = true;
        s += 13;
    } else if (strcasecmp(s, "WestwardSave") == 0) {
        *out_is_save = true;
        s += 12;
    } else if (strncasecmp(s, "Westward/", 9) == 0) {
        s += 9;
    } else if (strcasecmp(s, "Westward") == 0) {
        s += 8;
    } else if (p->assets_dir[0] && strncasecmp(norm, p->assets_dir, strlen(p->assets_dir)) == 0) {
        s = norm + strlen(p->assets_dir);
        if (*s == '/') s++;
    } else if (p->save_dir[0] && strncasecmp(norm, p->save_dir, strlen(p->save_dir)) == 0) {
        *out_is_save = true;
        s = norm + strlen(p->save_dir);
        if (*s == '/') s++;
    }

    while (*s == '/') s++;
    while (s[0] == '.' && s[1] == '/') s += 2;
    if (strncasecmp(s, "Sandlot Games/Westward", 22) == 0) {
        *out_is_save = true;
    }
    snprintf(out_rel, cap, "%s", s);
    // Strip trailing slash
    size_t len = strlen(out_rel);
    while (len > 0 && out_rel[len - 1] == '/') out_rel[--len] = '\0';
    return true;
}

bool ww_vfs_init(WWProcess* p) {
    WWVfsIndex* idx = (WWVfsIndex*)calloc(1, sizeof(WWVfsIndex));
    if (!idx) return false;
    if (p->save_dir[0]) vfs_mkdir_p(p->save_dir);

#ifdef WW_ANDROID_APP
    if (p->android_asset_mgr) {
        AAssetManager* mgr = (AAssetManager*)p->android_asset_mgr;
        AAsset* di = AAssetManager_open(mgr, "ww/dir_index.txt", AASSET_MODE_BUFFER);
        if (di) {
            size_t sz = (size_t)AAsset_getLength(di);
            char* buf = (char*)malloc(sz + 1);
            if (buf) {
                AAsset_read(di, buf, sz);
                buf[sz] = '\0';
                char* line = buf;
                while (line && *line) {
                    char* nl = strchr(line, '\n');
                    if (nl) *nl = '\0';
                    if (line[0] == 'F' && line[1] == '\t') {
                        char* t1 = line + 2;
                        char* t2 = strchr(t1, '\t');
                        if (t2) {
                            *t2 = '\0';
                            char* fname = t2 + 1;
                            char* t3 = strchr(fname, '\t');
                            uint32_t fsz = 0;
                            if (t3) { *t3 = '\0'; fsz = (uint32_t)strtoul(t3 + 1, NULL, 10); }
                            char rel[512], asset_p[512];
                            if (t1[0]) {
                                snprintf(rel, sizeof(rel), "%s/%s", t1, fname);
                                snprintf(asset_p, sizeof(asset_p), "ww/assets/%s/%s", t1, fname);
                            } else {
                                snprintf(rel, sizeof(rel), "%s", fname);
                                snprintf(asset_p, sizeof(asset_p), "ww/assets/%s", fname);
                            }
                            vfs_index_add(idx, rel, asset_p, false, fsz);
                        }
                    } else if (line[0] == 'D' && line[1] == '\t') {
                        char* drel = line + 2;
                        vfs_index_add(idx, drel, drel, true, 0);
                    }
                    line = nl ? nl + 1 : NULL;
                }
                free(buf);
            }
            AAsset_close(di);
        }
    }
#endif
    if (p->assets_dir[0] && idx->count == 0) {
        vfs_scan_host_dir(idx, p->assets_dir, "");
    }
    if (idx->count > 1) qsort(idx->entries, idx->count, sizeof(WWVfsEntry), vfs_entry_cmp);
    p->vfs_index = idx;
    VFS_LOG("Indexed %zu VFS entries (assets=%s, save=%s)", idx->count, p->assets_dir, p->save_dir);
    return true;
}

void ww_vfs_shutdown(WWProcess* p) {
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    if (!idx) return;
#ifdef WW_ANDROID_APP
    for (size_t i = 0; i < idx->cache_count; i++) {
        if (idx->cache[i].asset) AAsset_close(idx->cache[i].asset);
        else if (idx->cache[i].owns_buf) free((void*)idx->cache[i].buf);
    }
    idx->cache_count = 0;
#endif
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->entries[i].key_lower);
        free(idx->entries[i].real_path);
    }
    free(idx->entries);
    free(idx);
    p->vfs_index = NULL;
}

void ww_vfs_resolve_writable(WWProcess* p, const char* win_path, char* out, size_t cap) {
    char rel[512];
    bool is_save = false;
    vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save);
    if (rel[0]) snprintf(out, cap, "%s/%s", p->save_dir, rel);
    else snprintf(out, cap, "%s", p->save_dir);
}

static bool vfs_find_in_save_ci(const char* save_dir, const char* rel, char* out, size_t cap) {
    snprintf(out, cap, "%s/%s", save_dir, rel);
    struct stat st;
    if (stat(out, &st) == 0) return true;
    // Case-insensitive walk inside save_dir
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", save_dir);
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", rel);
    char* tok = copy;
    while (tok && *tok) {
        char* slash = strchr(tok, '/');
        if (slash) *slash = '\0';
        DIR* d = opendir(cur);
        if (!d) return false;
        struct dirent* de;
        bool matched = false;
        while ((de = readdir(d)) != NULL) {
            if (strcasecmp(de->d_name, tok) == 0) {
                size_t cl = strlen(cur);
                snprintf(cur + cl, sizeof(cur) - cl, "/%s", de->d_name);
                matched = true;
                break;
            }
        }
        closedir(d);
        if (!matched) return false;
        tok = slash ? slash + 1 : NULL;
    }
    snprintf(out, cap, "%s", cur);
    return stat(out, &st) == 0;
}

FILE* ww_vfs_open_read(WWProcess* p, const char* win_path, size_t* out_size) {
    if (out_size) *out_size = 0;
    char rel[512];
    bool is_save = false;
    if (!vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save)) return NULL;

    // 1. Look up in indexed read-only game assets first (O(log N) in RAM, 0 syscalls)
    char low[512];
    str_to_lower(rel, low, sizeof(low));
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    const WWVfsEntry* e = vfs_find_entry(idx, low);

    // 2. Check writable save_dir first for user saves & runtime-decompressed packs
    //    (e.g. Westward_00.data / Westward_02.data), but skip flash opendir scans
    //    for large >=1MB read-only packs that live directly in assets (Westward_01.data)!
    bool skip_save = (e && !e->is_dir && e->size >= 1048576u);
    char save_path[1024];
    if (!skip_save && p->save_dir[0] && rel[0] &&
        vfs_find_in_save_ci(p->save_dir, rel, save_path, sizeof(save_path))) {
        struct stat st;
        if (stat(save_path, &st) == 0 && !S_ISDIR(st.st_mode)) {
            FILE* f = fopen(save_path, "rb");
            if (f) {
                if (out_size) *out_size = (size_t)st.st_size;
                return f;
            }
        }
    }

    if (getenv("WW_TRACE_VFS")) {
        fprintf(stderr, "[VFS] open_read('%s') -> rel='%s' %s (sz=%u)\n",
                win_path, rel, (e && !e->is_dir) ? e->real_path : "NOT_FOUND", e ? e->size : 0u);
    }
    if (!e || e->is_dir) return NULL;

#ifdef WW_ANDROID_APP
    if (p->android_asset_mgr && strncmp(e->real_path, "ww/", 3) == 0) {
        // Zero-copy cached AAsset lookup (eliminates 1,854 x 17.7 MB = 32.9 GB copy thrashing!)
        if (idx) {
            for (size_t i = 0; i < idx->cache_count; i++) {
                if (strcmp(idx->cache[i].path, e->real_path) == 0) {
                    if (out_size) *out_size = idx->cache[i].size;
                    return vfs_open_mem_buf_ex(idx->cache[i].buf, idx->cache[i].size, false, NULL);
                }
            }
        }
        AAsset* a = AAssetManager_open((AAssetManager*)p->android_asset_mgr, e->real_path, AASSET_MODE_BUFFER);
        if (!a) return NULL;
        size_t sz = (size_t)AAsset_getLength(a);
        const uint8_t* ptr = sz ? (const uint8_t*)AAsset_getBuffer(a) : NULL;
        if (ptr) {
            if (idx && sz >= 65536u && idx->cache_count < WW_ASSET_CACHE_MAX) {
                WWAssetCacheEntry* ce = &idx->cache[idx->cache_count++];
                snprintf(ce->path, sizeof(ce->path), "%s", e->real_path);
                ce->asset = a;
                ce->buf = ptr;
                ce->size = sz;
                ce->owns_buf = false;
                VFS_LOG("Cached zero-copy AAsset '%s' (%zu bytes)", ce->path, sz);
                if (out_size) *out_size = sz;
                return vfs_open_mem_buf_ex(ptr, sz, false, NULL);
            }
            if (out_size) *out_size = sz;
            return vfs_open_mem_buf_ex(ptr, sz, false, a);
        }
        // Fallback for any compressed APK asset where AAsset_getBuffer returns NULL
        uint8_t* buf = (uint8_t*)malloc(sz ? sz : 1);
        if (!buf) { AAsset_close(a); return NULL; }
        if (sz) AAsset_read(a, buf, sz);
        AAsset_close(a);
        if (idx && sz >= 65536u && idx->cache_count < WW_ASSET_CACHE_MAX) {
            WWAssetCacheEntry* ce = &idx->cache[idx->cache_count++];
            snprintf(ce->path, sizeof(ce->path), "%s", e->real_path);
            ce->asset = NULL;
            ce->buf = buf;
            ce->size = sz;
            ce->owns_buf = true;
            if (out_size) *out_size = sz;
            return vfs_open_mem_buf_ex(buf, sz, false, NULL);
        }
        if (out_size) *out_size = sz;
        return vfs_open_mem_buf_ex(buf, sz, true, NULL);
    }
#endif
    FILE* f = fopen(e->real_path, "rb");
    if (f && out_size) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        *out_size = sz > 0 ? (size_t)sz : 0;
    }
    return f;
}

FILE* ww_vfs_open_write(WWProcess* p, const char* win_path, bool create_always, bool append) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    char* slash = strrchr(host, '/');
    if (slash) {
        *slash = '\0';
        vfs_mkdir_p(host);
        *slash = '/';
    }
    if (append) return fopen(host, "a+b");
    if (create_always) return fopen(host, "w+b");
    FILE* f = fopen(host, "r+b");
    if (!f) f = fopen(host, "w+b");
    return f;
}

bool ww_vfs_read_all(WWProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size) {
    *out_buf = NULL;
    *out_size = 0;
    size_t sz = 0;
    FILE* f = ww_vfs_open_read(p, win_path, &sz);
    if (!f) return false;
    uint8_t* buf = (uint8_t*)malloc(sz ? sz : 1);
    if (!buf) { fclose(f); return false; }
    size_t got = sz ? fread(buf, 1, sz, f) : 0;
    fclose(f);
    *out_buf = buf;
    *out_size = got;
    return true;
}

bool ww_vfs_exists(WWProcess* p, const char* win_path, bool* is_dir) {
    if (is_dir) *is_dir = false;
    char rel[512];
    bool is_save = false;
    if (!vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save)) return false;
    if (!rel[0]) {
        if (is_dir) *is_dir = true;
        return true;
    }
    char save_path[1024];
    if (p->save_dir[0] && vfs_find_in_save_ci(p->save_dir, rel, save_path, sizeof(save_path))) {
        struct stat st;
        if (stat(save_path, &st) == 0) {
            if (is_dir) *is_dir = S_ISDIR(st.st_mode);
            return true;
        }
    }
    char low[512];
    str_to_lower(rel, low, sizeof(low));
    const WWVfsEntry* e = vfs_find_entry((const WWVfsIndex*)p->vfs_index, low);
    if (e) {
        if (is_dir) *is_dir = e->is_dir;
        return true;
    }
    return false;
}

bool ww_vfs_mkdir(WWProcess* p, const char* win_path) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    vfs_mkdir_p(host);
    struct stat st;
    return stat(host, &st) == 0 && S_ISDIR(st.st_mode);
}

bool ww_vfs_delete(WWProcess* p, const char* win_path) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    return unlink(host) == 0 || rmdir(host) == 0;
}

bool ww_vfs_move(WWProcess* p, const char* src_win, const char* dst_win) {
    char src[1024], dst[1024];
    ww_vfs_resolve_writable(p, src_win, src, sizeof(src));
    ww_vfs_resolve_writable(p, dst_win, dst, sizeof(dst));
    return rename(src, dst) == 0;
}

bool ww_vfs_copy(WWProcess* p, const char* src_win, const char* dst_win) {
    uint8_t* buf = NULL;
    size_t sz = 0;
    if (!ww_vfs_read_all(p, src_win, &buf, &sz)) return false;
    FILE* out = ww_vfs_open_write(p, dst_win, true, false);
    if (!out) { free(buf); return false; }
    bool ok = (sz == 0) || (fwrite(buf, 1, sz, out) == sz);
    fclose(out);
    free(buf);
    return ok;
}

static bool wildcard_match_ci(const char* pat, const char* str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return true;
            while (*str) {
                if (wildcard_match_ci(pat, str)) return true;
                str++;
            }
            return false;
        } else if (*pat == '?') {
            if (!*str) return false;
            pat++; str++;
        } else {
            if (tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return false;
            pat++; str++;
        }
    }
    return *str == '\0';
}

static void find_add(WWFindHandle* fh, const char* name, bool is_dir, uint32_t size) {
    for (size_t i = 0; i < fh->count; i++) {
        if (strcasecmp(fh->names[i], name) == 0) return;
    }
    size_t n = fh->count + 1;
    fh->names = (char**)realloc(fh->names, n * sizeof(char*));
    fh->is_dirs = (bool*)realloc(fh->is_dirs, n * sizeof(bool));
    fh->sizes = (uint32_t*)realloc(fh->sizes, n * sizeof(uint32_t));
    fh->names[fh->count] = strdup(name);
    fh->is_dirs[fh->count] = is_dir;
    fh->sizes[fh->count] = size;
    fh->count = n;
}

bool ww_vfs_list_dir(WWProcess* p, const char* win_dir, const char* pattern, WWFindHandle* out) {
    char rel[512];
    bool is_save = false;
    vfs_normalize_path(p, win_dir, rel, sizeof(rel), &is_save);
    char low_dir[512];
    str_to_lower(rel, low_dir, sizeof(low_dir));
    size_t dir_len = strlen(low_dir);

    // 1. Scan save_dir matching directory
    char save_path[1024];
    if (p->save_dir[0]) {
        if (rel[0]) snprintf(save_path, sizeof(save_path), "%s/%s", p->save_dir, rel);
        else snprintf(save_path, sizeof(save_path), "%s", p->save_dir);
        DIR* d = opendir(save_path);
        if (d) {
            struct dirent* de;
            while ((de = readdir(d)) != NULL) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                if (!wildcard_match_ci(pattern, de->d_name)) continue;
                char full[1024];
                snprintf(full, sizeof(full), "%s/%s", save_path, de->d_name);
                struct stat st;
                if (stat(full, &st) == 0) {
                    find_add(out, de->d_name, S_ISDIR(st.st_mode), (uint32_t)st.st_size);
                }
            }
            closedir(d);
        }
    }

    // 2. Scan indexed read-only assets
    const WWVfsIndex* idx = (const WWVfsIndex*)p->vfs_index;
    if (idx) {
        for (size_t i = 0; i < idx->count; i++) {
            const char* k = idx->entries[i].key_lower;
            const char* sub = NULL;
            if (dir_len == 0) {
                if (strchr(k, '/') == NULL) sub = k;
            } else if (strncmp(k, low_dir, dir_len) == 0 && k[dir_len] == '/') {
                const char* rem = k + dir_len + 1;
                if (strchr(rem, '/') == NULL) sub = rem;
            }
            if (sub && wildcard_match_ci(pattern, sub)) {
                const char* base = strrchr(idx->entries[i].real_path, '/');
                const char* disp = base ? base + 1 : sub;
                find_add(out, disp, idx->entries[i].is_dir, idx->entries[i].size);
            }
        }
    }
    return out->count > 0;
}
