#define _GNU_SOURCE
#include "ww_runtime.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "WWAndroid", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WWAndroid", __VA_ARGS__)

static const char* kVertSrc =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char* kFragSrc =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() {\n"
    "  gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
    "}\n";

typedef struct {
    JavaVM* jvm;
    jobject activity_ref;
    jmethodID mid_decode_img;
    jmethodID mid_msgbox;
    jmethodID mid_fatal_err;

    AAssetManager* asset_mgr;
    char save_dir[512];

    uint8_t* arena;
    WWProcess* proc;
    atomic_bool proc_alive;
    atomic_bool in_messagebox;
    pthread_t game_tid;
    pthread_t gl_tid;
    bool started;
    atomic_bool stop_requested;
    atomic_bool gl_stop;
    atomic_bool paused;
    atomic_bool aspect_fill;
    atomic_bool muted;
    atomic_int ime_inset_px;
    atomic_int cam_pad_mask;

    // Triple-buffered 800x600 RGBA8888 frame handoff (game thread -> GL thread)
    pthread_mutex_t frame_mu;
    pthread_cond_t frame_cv;
    uint32_t* frames[3];
    int write_idx;
    int ready_idx;
    int draw_idx;
    bool has_new_frame;
    int frame_w;
    int frame_h;

    // NativeWindow handoff
    pthread_mutex_t win_mu;
    ANativeWindow* pending_win;
    bool win_changed;
    int view_w;
    int view_h;
    int vp_x, vp_y, vp_w, vp_h; // Current rendered viewport (top-left origin in view px)
} WWAndroidApp;

static WWAndroidApp g_app;

static JNIEnv* attach_jni(bool* did_attach) {
    *did_attach = false;
    if (!g_app.jvm) return NULL;
    JNIEnv* env = NULL;
    jint r = (*g_app.jvm)->GetEnv(g_app.jvm, (void**)&env, JNI_VERSION_1_6);
    if (r == JNI_OK) return env;
    if ((*g_app.jvm)->AttachCurrentThread(g_app.jvm, &env, NULL) == JNI_OK) {
        *did_attach = true;
        return env;
    }
    return NULL;
}

static void detach_jni(bool did_attach) {
    if (did_attach && g_app.jvm) {
        (*g_app.jvm)->DetachCurrentThread(g_app.jvm);
    }
}

// Fallback image decoder wired into ww_gapidraw.c for progressive Adobe JPEGs that stb_image rejects
static uint32_t* on_android_decode_image(void* user, const uint8_t* data, size_t size, int* out_w, int* out_h) {
    (void)user;
    if (!g_app.activity_ref || !g_app.mid_decode_img || !data || size == 0) return NULL;
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return NULL;

    jbyteArray jbytes = (*env)->NewByteArray(env, (jsize)size);
    if (!jbytes) { detach_jni(did_attach); return NULL; }
    (*env)->SetByteArrayRegion(env, jbytes, 0, (jsize)size, (const jbyte*)data);

    jintArray jres = (jintArray)(*env)->CallObjectMethod(env, g_app.activity_ref, g_app.mid_decode_img, jbytes);
    (*env)->DeleteLocalRef(env, jbytes);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        detach_jni(did_attach);
        return NULL;
    }
    if (!jres) { detach_jni(did_attach); return NULL; }

    jsize len = (*env)->GetArrayLength(env, jres);
    if (len < 3) {
        (*env)->DeleteLocalRef(env, jres);
        detach_jni(did_attach);
        return NULL;
    }
    jint* arr = (*env)->GetIntArrayElements(env, jres, NULL);
    int w = arr[0];
    int h = arr[1];
    uint32_t* rgba = NULL;
    if (w > 0 && h > 0 && (size_t)w * (size_t)h + 2u <= (size_t)len) {
        size_t n = (size_t)w * (size_t)h;
        rgba = (uint32_t*)malloc(n * 4u);
        if (rgba) {
            // Android Bitmap.getPixels returns ARGB_8888 (0xAARRGGBB); convert to RGBA8888 (0xAABBGGRR)
            for (size_t i = 0; i < n; i++) {
                uint32_t p = (uint32_t)arr[i + 2];
                uint32_t a = (p >> 24) & 0xFFu;
                uint32_t r = (p >> 16) & 0xFFu;
                uint32_t g = (p >>  8) & 0xFFu;
                uint32_t b = (p >>  0) & 0xFFu;
                rgba[i] = r | (g << 8) | (b << 16) | (a << 24);
            }
            *out_w = w;
            *out_h = h;
        }
    }
    (*env)->ReleaseIntArrayElements(env, jres, arr, JNI_ABORT);
    (*env)->DeleteLocalRef(env, jres);
    detach_jni(did_attach);
    return rgba;
}

// Native Android AlertDialog bridge for Win32 MessageBoxA
static int on_android_messagebox(void* user, const char* caption, const char* text, uint32_t flags) {
    (void)user;
    if (!g_app.activity_ref || !g_app.mid_msgbox) return 1; // IDOK
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return 1;

    atomic_store(&g_app.in_messagebox, true);
    jstring jcap = (*env)->NewStringUTF(env, caption ? caption : "Westward");
    jstring jtxt = (*env)->NewStringUTF(env, text ? text : "");
    jint rc = (*env)->CallIntMethod(env, g_app.activity_ref, g_app.mid_msgbox, jcap, jtxt, (jint)flags);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        rc = 1;
    }
    (*env)->DeleteLocalRef(env, jcap);
    (*env)->DeleteLocalRef(env, jtxt);
    atomic_store(&g_app.in_messagebox, false);
    detach_jni(did_attach);
    return (int)rc;
}

// Surface any recomp_unimplemented() trap immediately on-screen instead of silently freezing!
static void on_android_error(void* user, const char* msg) {
    (void)user;
    LOGE("FATAL TRAP: %s", msg ? msg : "unknown");
    if (!g_app.activity_ref || !g_app.mid_fatal_err) return;
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return;

    atomic_store(&g_app.in_messagebox, true);
    jstring jmsg = (*env)->NewStringUTF(env, msg ? msg : "Unknown runtime trap");
    (*env)->CallVoidMethod(env, g_app.activity_ref, g_app.mid_fatal_err, jmsg);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    (*env)->DeleteLocalRef(env, jmsg);
    detach_jni(did_attach);
}

static void on_game_present(void* user, const uint32_t* rgba, int w, int h) {
    (void)user;
    if (!rgba || w <= 0 || h <= 0) return;
    if (w > WW_SCREEN_W || h > WW_SCREEN_H) return;

    pthread_mutex_lock(&g_app.frame_mu);
    int wi = g_app.write_idx;
    if (g_app.frames[wi]) {
        memcpy(g_app.frames[wi], rgba, (size_t)w * (size_t)h * 4u);
    }
    int old_ready = g_app.ready_idx;
    g_app.ready_idx = wi;
    g_app.write_idx = old_ready;
    g_app.frame_w = w;
    g_app.frame_h = h;
    g_app.has_new_frame = true;
    pthread_cond_signal(&g_app.frame_cv);
    pthread_mutex_unlock(&g_app.frame_mu);
}

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        LOGE("Shader compile error: %s", log);
    }
    return s;
}

static void compute_viewport(int vw, int vh, bool fill, int ime_px, int* ox, int* oy, int* ow, int* oh) {
    if (vw <= 0 || vh <= 0) { *ox = 0; *oy = 0; *ow = 1; *oh = 1; return; }
    int x = 0, y = 0, w = vw, h = vh;
    if (!fill) {
        const float target = (float)WW_SCREEN_W / (float)WW_SCREEN_H;
        const float cur = (float)vw / (float)vh;
        if (cur > target) {
            w = (int)(vh * target + 0.5f);
            x = (vw - w) / 2;
        } else {
            h = (int)(vw / target + 0.5f);
            y = (vh - h) / 2;
        }
    }
    // Shift viewport upward smoothly when Android IME covers the active UIEditBox
    if (ime_px > 0 && g_app.proc && g_app.proc->ime_visible) {
        int box_bottom_game = g_app.proc->ime_y + g_app.proc->ime_h + 24;
        if (box_bottom_game > WW_SCREEN_H) box_bottom_game = WW_SCREEN_H;
        int box_bottom_view = y + (box_bottom_game * h) / WW_SCREEN_H;
        int visible_bottom = vh - ime_px - 12;
        if (box_bottom_view > visible_bottom) {
            int shift = box_bottom_view - visible_bottom;
            int max_shift = (h * 45) / 100;
            if (shift > max_shift) shift = max_shift;
            y -= shift;
        }
    }
    *ox = x; *oy = y; *ow = w; *oh = h;
}

static void* gl_thread_main(void* arg) {
    (void)arg;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = NULL;
    ANativeWindow* cur_win = NULL;
    GLuint prog = 0, tex = 0;
    GLint a_pos = -1, a_uv = -1, u_tex = -1;
    int tex_w = 0, tex_h = 0;

    static const GLfloat kQuad[16] = {
        // x,     y,    u,    v
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };

    while (!atomic_load(&g_app.gl_stop)) {
        // Check for window creation/destruction
        pthread_mutex_lock(&g_app.win_mu);
        bool changed = g_app.win_changed;
        ANativeWindow* next_win = g_app.pending_win;
        if (changed) {
            g_app.win_changed = false;
            if (next_win) ANativeWindow_acquire(next_win);
        }
        pthread_mutex_unlock(&g_app.win_mu);

        if (changed) {
            if (surf != EGL_NO_SURFACE) {
                eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                eglDestroySurface(dpy, surf);
                surf = EGL_NO_SURFACE;
            }
            if (cur_win) {
                ANativeWindow_release(cur_win);
                cur_win = NULL;
            }
            cur_win = next_win;
            if (cur_win) {
                if (dpy == EGL_NO_DISPLAY) {
                    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
                    eglInitialize(dpy, NULL, NULL);
                    const EGLint cfg_attr[] = {
                        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                        EGL_NONE
                    };
                    EGLint n = 0;
                    eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n);
                    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
                    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
                }
                surf = eglCreateWindowSurface(dpy, cfg, cur_win, NULL);
                if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx)) {
                    eglSwapInterval(dpy, 1);
                    tex_w = 0; tex_h = 0; // Force full texture upload after surface recreation
                    if (!prog) {
                        GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
                        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
                        prog = glCreateProgram();
                        glAttachShader(prog, vs);
                        glAttachShader(prog, fs);
                        glLinkProgram(prog);
                        glDeleteShader(vs);
                        glDeleteShader(fs);
                        a_pos = glGetAttribLocation(prog, "a_pos");
                        a_uv  = glGetAttribLocation(prog, "a_uv");
                        u_tex = glGetUniformLocation(prog, "u_tex");

                        glGenTextures(1, &tex);
                        glBindTexture(GL_TEXTURE_2D, tex);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    }
                }
            }
        }

        if (surf == EGL_NO_SURFACE || atomic_load(&g_app.paused)) {
            usleep(16000);
            continue;
        }

        pthread_mutex_lock(&g_app.frame_mu);
        if (!g_app.has_new_frame) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 16000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_app.frame_cv, &g_app.frame_mu, &ts);
        }
        bool upload = g_app.has_new_frame;
        int fw = g_app.frame_w;
        int fh = g_app.frame_h;
        if (upload) {
            int old_draw = g_app.draw_idx;
            g_app.draw_idx = g_app.ready_idx;
            g_app.ready_idx = old_draw;
            g_app.has_new_frame = false;
        }
        const uint32_t* pixels = g_app.frames[g_app.draw_idx];
        pthread_mutex_unlock(&g_app.frame_mu);

        EGLint vw = 0, vh = 0;
        eglQuerySurface(dpy, surf, EGL_WIDTH, &vw);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &vh);
        g_app.view_w = vw;
        g_app.view_h = vh;

        int vx, vy, vpw, vph;
        compute_viewport(vw, vh, atomic_load(&g_app.aspect_fill), atomic_load(&g_app.ime_inset_px),
                         &vx, &vy, &vpw, &vph);
        g_app.vp_x = vx; g_app.vp_y = vy; g_app.vp_w = vpw; g_app.vp_h = vph;

        glViewport(0, 0, vw, vh);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        if (pixels && fw > 0 && fh > 0) {
            glBindTexture(GL_TEXTURE_2D, tex);
            if (fw != tex_w || fh != tex_h) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fw, fh, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                tex_w = fw; tex_h = fh;
            } else if (upload) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            }

            // Convert top-left viewport (vx, vy, vpw, vph) to OpenGL bottom-left origin
            int gl_y = vh - (vy + vph);
            glViewport(vx, gl_y, vpw, vph);
            glUseProgram(prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glUniform1i(u_tex, 0);
            glEnableVertexAttribArray((GLuint)a_pos);
            glEnableVertexAttribArray((GLuint)a_uv);
            glVertexAttribPointer((GLuint)a_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), kQuad);
            glVertexAttribPointer((GLuint)a_uv,  2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), kQuad + 2);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }

        eglSwapBuffers(dpy, surf);
    }

    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
    }
    if (cur_win) ANativeWindow_release(cur_win);
    return NULL;
}

static void* game_thread_main(void* arg) {
    (void)arg;
    LOGI("Game thread booting Westward...");

    AAsset* img_asset = AAssetManager_open(g_app.asset_mgr, "ww/exe/image.bin", AASSET_MODE_BUFFER);
    if (!img_asset) {
        LOGE("Missing APK asset ww/exe/image.bin!");
        return NULL;
    }
    size_t img_sz = (size_t)AAsset_getLength(img_asset);
    uint8_t* img_buf = (uint8_t*)malloc(img_sz);
    if (!img_buf || (size_t)AAsset_read(img_asset, img_buf, img_sz) != img_sz) {
        LOGE("Failed to read ww/exe/image.bin (%zu bytes)", img_sz);
        free(img_buf);
        AAsset_close(img_asset);
        return NULL;
    }
    AAsset_close(img_asset);

    g_app.arena = (uint8_t*)mmap(NULL, 1ull << 32, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g_app.arena == MAP_FAILED) {
        LOGE("mmap 4GB guest arena failed!");
        free(img_buf);
        g_app.arena = NULL;
        return NULL;
    }

    WWProcess* p = (WWProcess*)calloc(1, sizeof(WWProcess));
    g_app.proc = p;
    if (!ww_process_init(p, g_app.arena, "", g_app.save_dir, g_app.asset_mgr)) {
        LOGE("ww_process_init failed");
        free(img_buf);
        return NULL;
    }
    p->touch_mode = true;
    p->on_present = on_game_present;
    p->on_error = on_android_error;
    p->on_decode_image = on_android_decode_image;
    p->on_messagebox = on_android_messagebox;
    p->cb_user = &g_app;
    if (atomic_load(&g_app.muted)) ww_bass_set_muted(p, true);
    if (atomic_load(&g_app.paused)) ww_set_paused(p, true);
    ww_set_camera_pad(p, (uint8_t)atomic_load(&g_app.cam_pad_mask));

    if (!ww_process_load_image(p, img_buf, img_sz)) {
        LOGE("ww_process_load_image failed");
        free(img_buf);
        return NULL;
    }
    free(img_buf);

    atomic_store(&g_app.proc_alive, true);
    int rc = ww_process_run(p);
    atomic_store(&g_app.proc_alive, false);
    LOGI("Westward exited rc=%d frames=%llu err='%s'", rc, (unsigned long long)p->frame_count, p->last_error);
    ww_process_shutdown(p);
    free(p);
    g_app.proc = NULL;
    if (g_app.arena) {
        munmap(g_app.arena, 1ull << 32);
        g_app.arena = NULL;
    }
    return NULL;
}

static bool map_view_to_game(float vx, float vy, int32_t* gx, int32_t* gy) {
    int x = g_app.vp_x, y = g_app.vp_y, w = g_app.vp_w, h = g_app.vp_h;
    if (w <= 0 || h <= 0) { *gx = 400; *gy = 300; return false; }
    float nx = (vx - (float)x) / (float)w;
    float ny = (vy - (float)y) / (float)h;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    *gx = (int32_t)(nx * (float)(WW_SCREEN_W - 1) + 0.5f);
    *gy = (int32_t)(ny * (float)(WW_SCREEN_H - 1) + 0.5f);
    return true;
}

// ---- JNI Exports (com.westward.recomp.MainActivity) ----

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    memset(&g_app, 0, sizeof(g_app));
    g_app.jvm = vm;
    pthread_mutex_init(&g_app.frame_mu, NULL);
    pthread_cond_init(&g_app.frame_cv, NULL);
    pthread_mutex_init(&g_app.win_mu, NULL);
    g_app.write_idx = 0;
    g_app.ready_idx = 1;
    g_app.draw_idx  = 2;
    for (int i = 0; i < 3; i++) {
        g_app.frames[i] = (uint32_t*)calloc((size_t)WW_SCREEN_W * (size_t)WW_SCREEN_H, 4u);
    }
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeStart(JNIEnv* env, jobject thiz, jobject jassets, jstring jsave) {
    if (g_app.started) return;
    g_app.started = true;
    atomic_store(&g_app.stop_requested, false);
    atomic_store(&g_app.gl_stop, false);

    g_app.activity_ref = (*env)->NewGlobalRef(env, thiz);
    jclass cls = (*env)->GetObjectClass(env, thiz);
    g_app.mid_decode_img = (*env)->GetMethodID(env, cls, "decodeImageFallback", "([B)[I");
    g_app.mid_msgbox     = (*env)->GetMethodID(env, cls, "showMessageBox", "(Ljava/lang/String;Ljava/lang/String;I)I");
    g_app.mid_fatal_err  = (*env)->GetMethodID(env, cls, "showFatalError", "(Ljava/lang/String;)V");
    g_app.asset_mgr = AAssetManager_fromJava(env, jassets);

    const char* sdir = (*env)->GetStringUTFChars(env, jsave, NULL);
    snprintf(g_app.save_dir, sizeof(g_app.save_dir), "%s", sdir ? sdir : "");
    if (sdir) (*env)->ReleaseStringUTFChars(env, jsave, sdir);

    pthread_create(&g_app.gl_tid, NULL, gl_thread_main, NULL);
    pthread_create(&g_app.game_tid, NULL, game_thread_main, NULL);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetSurface(JNIEnv* env, jobject thiz, jobject jsurface) {
    (void)thiz;
    ANativeWindow* nw = jsurface ? ANativeWindow_fromSurface(env, jsurface) : NULL;
    pthread_mutex_lock(&g_app.win_mu);
    if (g_app.pending_win) ANativeWindow_release(g_app.pending_win);
    g_app.pending_win = nw;
    g_app.win_changed = true;
    pthread_mutex_unlock(&g_app.win_mu);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetPaused(JNIEnv* env, jobject thiz, jboolean paused) {
    (void)env; (void)thiz;
    bool p = (paused != JNI_FALSE);
    atomic_store(&g_app.paused, p);
    if (g_app.proc) {
        ww_set_paused(g_app.proc, p);
    }
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetAspectFill(JNIEnv* env, jobject thiz, jboolean fill) {
    (void)env; (void)thiz;
    atomic_store(&g_app.aspect_fill, fill != JNI_FALSE);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetMuted(JNIEnv* env, jobject thiz, jboolean muted) {
    (void)env; (void)thiz;
    bool m = (muted != JNI_FALSE);
    atomic_store(&g_app.muted, m);
    if (g_app.proc) ww_bass_set_muted(g_app.proc, m);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetImeInset(JNIEnv* env, jobject thiz, jint px) {
    (void)env; (void)thiz;
    atomic_store(&g_app.ime_inset_px, (int)px);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeMouseMove(JNIEnv* env, jobject thiz, jfloat vx, jfloat vy, jboolean touching) {
    (void)env; (void)thiz;
    if (!g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_move(g_app.proc, gx, gy, touching != JNI_FALSE);
    }
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeMouseButton(JNIEnv* env, jobject thiz, jint btn, jboolean down, jfloat vx, jfloat vy, jboolean shift) {
    (void)env; (void)thiz;
    if (!g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_button(g_app.proc, (int)btn, down != JNI_FALSE, gx, gy, shift != JNI_FALSE);
    }
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeMouseWheel(JNIEnv* env, jobject thiz, jint delta, jfloat vx, jfloat vy) {
    (void)env; (void)thiz;
    if (!g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_wheel(g_app.proc, (int32_t)delta, gx, gy);
    }
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeKey(JNIEnv* env, jobject thiz, jint vk, jboolean down) {
    (void)env; (void)thiz;
    if (!g_app.proc) return;
    ww_inject_key(g_app.proc, (uint32_t)vk, down != JNI_FALSE);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeChar(JNIEnv* env, jobject thiz, jint ch) {
    (void)env; (void)thiz;
    if (!g_app.proc) return;
    ww_inject_char(g_app.proc, (uint16_t)ch);
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeSetCameraPad(JNIEnv* env, jobject thiz, jint mask) {
    (void)env; (void)thiz;
    atomic_store(&g_app.cam_pad_mask, (int)(mask & 0x0F));
    if (g_app.proc) ww_set_camera_pad(g_app.proc, (uint8_t)(mask & 0x0F));
}

JNIEXPORT jlong JNICALL
Java_com_westward_recomp_MainActivity_nativeGetFrameCount(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return -1;
    if (atomic_load(&g_app.in_messagebox)) return -2; // Suppress watchdog while modal dialog is shown
    return (jlong)g_app.proc->frame_count;
}

JNIEXPORT jstring JNICALL
Java_com_westward_recomp_MainActivity_nativeGetStallInfo(JNIEnv* env, jobject thiz) {
    (void)thiz;
    char buf[512];
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc || !g_app.arena) {
        snprintf(buf, sizeof(buf), "Game thread not running.");
    } else {
        WWProcess* p = g_app.proc;
        CpuContext* c = &p->cpu;
        uint32_t esp = c->esp;
        uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0;
        if (esp >= WW_STACK_BASE && esp + 24u < WW_STACK_TOP) {
            s0 = mem_rd32(c->mem, esp + 0u);
            s1 = mem_rd32(c->mem, esp + 4u);
            s2 = mem_rd32(c->mem, esp + 8u);
            s3 = mem_rd32(c->mem, esp + 12u);
            s4 = mem_rd32(c->mem, esp + 16u);
            s5 = mem_rd32(c->mem, esp + 20u);
        }
        snprintf(buf, sizeof(buf),
                 "frame=%llu paused=%d\neax=0x%08x ecx=0x%08x edx=0x%08x\nesp=0x%08x ebp=0x%08x\nstk: %08x %08x %08x %08x %08x %08x\nerr: %s",
                 (unsigned long long)p->frame_count, p->paused ? 1 : 0,
                 c->eax, c->ecx, c->edx, esp, c->ebp,
                 s0, s1, s2, s3, s4, s5,
                 p->last_error[0] ? p->last_error : "(none)");
        LOGE("WATCHDOG STALL: %s", buf);
    }
    return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT jint JNICALL
Java_com_westward_recomp_MainActivity_nativeGetUiState(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    WWProcess* p = g_app.proc;
    if (!p) return 0;
    uint32_t flags = 0;
    if (p->ime_visible) flags |= WW_STATE_IME_VISIBLE;
    if (p->ime_numeric) flags |= WW_STATE_IME_NUMERIC;
    if (p->quit_requested || p->exited) flags |= WW_STATE_QUIT;
    if (p->first_nonblack_presented) flags |= WW_STATE_FIRST_FRAME;
    bool in_menu = (p->last_menu_frame > 0 && (p->frame_count - p->last_menu_frame) <= 4u);
    if (!in_menu && p->frame_count > 120) flags |= WW_STATE_IN_GAME;
    return (jint)flags;
}

JNIEXPORT void JNICALL
Java_com_westward_recomp_MainActivity_nativeShutdown(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (!g_app.started) return;
    atomic_store(&g_app.stop_requested, true);
    atomic_store(&g_app.gl_stop, true);
    if (g_app.proc) ww_request_quit(g_app.proc);
    pthread_cond_broadcast(&g_app.frame_cv);
}
