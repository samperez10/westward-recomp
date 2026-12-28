#ifndef WW_RUNTIME_H
#define WW_RUNTIME_H

#include "recomp_runtime.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Guest memory layout (4 GB PROT_NONE mmap arena; PE sections up to 0x04165000)
#define WW_STACK_BASE   0x05000000u
#define WW_STACK_SIZE   0x00400000u  // 4 MB guest stack
#define WW_STACK_TOP    (WW_STACK_BASE + WW_STACK_SIZE - 0x100u)
#define WW_TEB_VA       0x05500000u
#define WW_HEAP_START   0x06000000u
#define WW_HEAP_LIMIT   0x3C000000u  // ~864 MB guest heap
#define WW_THUNK_BASE   0x7E000000u
#define WW_MAX_THUNKS   256u

#define WW_SCREEN_W     800
#define WW_SCREEN_H     600

#define WW_MAIN_HWND    0x00030002u

// UI state flags exposed to Android UI
#define WW_STATE_IME_VISIBLE   (1u << 0)
#define WW_STATE_IME_NUMERIC   (1u << 1)
#define WW_STATE_QUIT          (1u << 2)
#define WW_STATE_IN_GAME       (1u << 3)
#define WW_STATE_EDGE_SCROLL   (1u << 4)
#define WW_STATE_FIRST_FRAME   (1u << 5)

typedef struct {
    char dll[64];
    char name[128];
} WWThunkEntry;

typedef struct {
    bool used;
    FILE* fp;
    char path[512];
    bool writable;
} WWFileHandle;

#define WW_MAX_FILES 256
#define WW_MAX_FINDS 64
#define WW_MAX_EVENTS 64
#define WW_MAX_TLS   64

typedef struct {
    bool used;
    bool signaled;
    bool manual_reset;
    char name[128];
} WWEventObj;

typedef struct {
    bool used;
    char dir_win[512];
    char pattern[256];
    char** names;
    bool* is_dirs;
    uint32_t* sizes;
    size_t count;
    size_t pos;
} WWFindHandle;

// Win32 message ring buffer
typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time_ms;
    int32_t pt_x, pt_y;
} WWWinMsg;

#define WW_MSG_QUEUE_CAP 512

typedef void (*WWPresentCallback)(void* user, const uint32_t* rgba8888, int w, int h);
typedef void (*WWErrorCallback)(void* user, const char* msg);
typedef int  (*WWMessageBoxCallback)(void* user, const char* caption, const char* text, uint32_t flags);
typedef void (*WWHelpCallback)(void* user, const char* target);

typedef struct WWProcess {
    CpuContext cpu; // MUST be first field so (WWProcess*)ctx cast is valid!

    // Paths & VFS
    char assets_dir[512];
    char save_dir[512];
    char cur_dir[512];
    void* android_asset_mgr; // AAssetManager* on Android, NULL on host
    void* vfs_index;

    // Timing
    uint64_t boot_us;
    uint64_t paused_us;
    uint64_t pause_start_us;
    atomic_bool paused;
    bool headless_fast;

    // Guest heap (power-of-2 freelist)
    uint32_t heap_next;
    uint32_t free_blocks[27];

    // Dynamic thunks (GetProcAddress)
    WWThunkEntry thunks[WW_MAX_THUNKS];
    uint32_t thunk_count;

    // Win32 handles & TLS
    WWFileHandle files[WW_MAX_FILES];
    WWFindHandle finds[WW_MAX_FINDS];
    WWEventObj events[WW_MAX_EVENTS];
    uint32_t tls_values[WW_MAX_TLS];
    bool tls_used[WW_MAX_TLS];

    // Window & input state
    uint32_t main_hwnd;
    uint32_t wndproc_va;
    uint32_t wnd_user_data;
    uint32_t wnd_style;
    uint32_t wnd_ex_style;
    uint32_t capture_hwnd;
    int32_t mouse_x, mouse_y;
    bool touch_down;         // True while finger active; false parks polled GetCursorPos away from edges
    bool touch_mode;         // Android touch mode: park idle cursor away from edges & hide idle cursor sprite
    bool hw_mouse_active;    // True when USB/BT mouse hover/click is active (keeps PC cursor always visible)
    uint32_t mouse_buttons;  // MK_LBUTTON=1, MK_RBUTTON=2, MK_SHIFT=4, MK_CONTROL=8
    bool cursor_visible;
    bool shift_down;
    bool ctrl_down;
    int  order_shift_frames; // Keeps [0x524384]+0x98 asserted across press & release game ticks

    // Win32 message queue
    WWWinMsg msg_q[WW_MSG_QUEUE_CAP];
    uint32_t msg_head, msg_tail, msg_count;

    // Cooperative render / frame stepping (CGapiApplication::Run hook)
    uint32_t app_this_va;        // CWestwardApp* / CGapiApplication*
    uint32_t render_thread_fn;   // Registered CreateThread start routine
    uint32_t render_thread_arg;  // Parameter to render thread
    bool cooperative_running;
    bool frame_presented;
    bool first_nonblack_presented;
    uint32_t* present_rgba;      // 800x600 RGBA8888 host copy
    uint64_t frame_count;
    uint32_t max_frames;         // Optional host headless limit (0 = unlimited)
    WWPresentCallback on_present;
    WWErrorCallback on_error;
    WWMessageBoxCallback on_messagebox;
    WWHelpCallback on_open_help;
    uint32_t* (*on_decode_image)(void* user, const uint8_t* data, size_t size, int* out_w, int* out_h);
    void* cb_user;

    // Lifecycle & boot progress
    atomic_bool quit_requested;
    bool exited;
    int exit_code;
    jmp_buf exit_jb;
    bool exit_jb_valid;
    atomic_int boot_stage;         // 0..5 real boot milestone
    atomic_int boot_assets_loaded; // Decoded surface/sample count during startup

    // Subsystem opaque states
    void* gapi_state;
    void* gdi_state;
    void* audio_state;
    void* zlib_state;

    // UI / IME state
    bool muted;
    bool ime_visible;
    bool ime_numeric;
    uint32_t ime_box_va;
    int32_t ime_x, ime_y, ime_w, ime_h;
    uint64_t last_menu_frame;
    uint64_t last_gameplay_frame;

    // Last error message
    char last_error[384];

    // Android virtual analog camera pad ([-1000..+1000] normalized X/Y)
    atomic_int cam_pad_dx;
    atomic_int cam_pad_dy;
    uint64_t last_cam_pan_us;
} WWProcess;

// Process lifecycle
bool ww_process_init(WWProcess* p, uint8_t* arena, const char* assets_dir, const char* save_dir, void* android_asset_mgr);
bool ww_process_load_image(WWProcess* p, const void* image_data, size_t image_size);
int  ww_process_run(WWProcess* p);
void ww_process_shutdown(WWProcess* p);

// Guest memory & heap helpers
uint32_t ww_heap_alloc(WWProcess* p, uint32_t bytes, bool zero);
uint32_t ww_heap_realloc(WWProcess* p, uint32_t ptr, uint32_t bytes, bool zero);
uint32_t ww_heap_size(WWProcess* p, uint32_t ptr);
bool     ww_heap_free(WWProcess* p, uint32_t ptr);
uint32_t ww_register_thunk(WWProcess* p, const char* dll, const char* name);
bool     ww_dispatch_external(WWProcess* p, uint32_t va);

// Timing
uint64_t ww_now_us(WWProcess* p);
uint32_t ww_now_ms(WWProcess* p);
void     ww_set_paused(WWProcess* p, bool paused);

// VFS
bool  ww_vfs_init(WWProcess* p);
void  ww_vfs_shutdown(WWProcess* p);
FILE* ww_vfs_open_read(WWProcess* p, const char* win_path, size_t* out_size);
FILE* ww_vfs_open_write(WWProcess* p, const char* win_path, bool create_always, bool append);
bool  ww_vfs_read_all(WWProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size);
bool  ww_vfs_exists(WWProcess* p, const char* win_path, bool* is_dir);
bool  ww_vfs_mkdir(WWProcess* p, const char* win_path);
bool  ww_vfs_delete(WWProcess* p, const char* win_path);
bool  ww_vfs_move(WWProcess* p, const char* src_win, const char* dst_win);
bool  ww_vfs_copy(WWProcess* p, const char* src_win, const char* dst_win);
void  ww_vfs_resolve_writable(WWProcess* p, const char* win_path, char* out, size_t cap);
bool  ww_vfs_list_dir(WWProcess* p, const char* win_dir, const char* pattern, WWFindHandle* out);

// Win32 message queue & input injection (thread-safe)
void ww_post_msg(WWProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool ww_peek_msg(WWProcess* p, WWWinMsg* out, bool remove);
void ww_pump_messages(WWProcess* p);
void ww_inject_mouse_move(WWProcess* p, int32_t gx, int32_t gy, bool touching);
void ww_inject_mouse_button(WWProcess* p, int btn, bool down, int32_t gx, int32_t gy, bool shift);
void ww_inject_mouse_wheel(WWProcess* p, int32_t delta, int32_t gx, int32_t gy);
void ww_inject_key(WWProcess* p, uint32_t vk, bool down);
void ww_inject_char(WWProcess* p, uint16_t ch);
void ww_set_camera_pad(WWProcess* p, uint8_t mask);
void ww_set_camera_pad_vec(WWProcess* p, int16_t dx, int16_t dy);
void ww_set_hw_mouse(WWProcess* p, bool active);
void ww_request_quit(WWProcess* p);

// Import handlers by DLL
bool ww_win32_call(WWProcess* p, const char* dll, const char* sym);
bool ww_gdi_call(WWProcess* p, const char* dll, const char* sym);
bool ww_gapidraw_call(WWProcess* p, const char* dll, const char* sym);
bool ww_bass_call(WWProcess* p, const char* dll, const char* sym);
bool ww_zlib_call(WWProcess* p, const char* dll, const char* sym);

// GapiDraw + GDI bridge
void     ww_gapidraw_init(WWProcess* p);
void     ww_gapidraw_shutdown(WWProcess* p);
uint32_t ww_gapidraw_acquire_surface_dc(WWProcess* p, uint32_t surf_va);
void     ww_gapidraw_release_surface_dc(WWProcess* p, uint32_t surf_va, uint32_t hdc);
bool     ww_gapidraw_get_dc_pixels(WWProcess* p, uint32_t hdc, uint32_t** out_rgba, int* out_w, int* out_h);

// GDI lifecycle
void     ww_gdi_init(WWProcess* p);
void     ww_gdi_shutdown(WWProcess* p);
uint32_t ww_gdi_alloc_surface_dc(WWProcess* p, uint32_t surf_va);
void     ww_gdi_free_dc(WWProcess* p, uint32_t hdc);
uint32_t ww_gdi_get_window_dc(WWProcess* p, uint32_t hwnd);

// Audio (BASS 2.1) lifecycle
void ww_bass_init(WWProcess* p);
void ww_bass_shutdown(WWProcess* p);
void ww_bass_set_paused(WWProcess* p, bool paused);
void ww_bass_set_muted(WWProcess* p, bool muted);

// zlib1 lifecycle
void ww_zlib_init(WWProcess* p);
void ww_zlib_shutdown(WWProcess* p);

// SecuROM Idiom F dispatcher hook
bool ww_securom_f_dispatch(WWProcess* p, uint32_t va);

// Guest calling helpers
void ww_call_guest_stdcall4(WWProcess* p, uint32_t fn_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
void ww_call_guest_thiscall0(WWProcess* p, uint32_t fn_va, uint32_t this_va);
void ww_call_guest_thiscall2(WWProcess* p, uint32_t fn_va, uint32_t this_va, uint32_t a0, uint32_t a1);

#ifdef __cplusplus
}
#endif

#endif // WW_RUNTIME_H
