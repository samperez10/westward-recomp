#define _GNU_SOURCE
#include "ww_runtime.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis.c"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_FLAC
#define MA_NO_MP3
#define MA_NO_VORBIS
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#ifdef WW_ANDROID_APP
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_AAUDIO
#define MA_ENABLE_OPENSL
#endif
#include "miniaudio.h"

// Full BASS 2.1 (15 exports) audio shim backed by miniaudio + stb_vorbis:
//   - Decodes OGG Vorbis for BOTH BASS_StreamCreateFileUser (via lifted BASS 2.1
//     STREAMFILEPROC at 0x004BCE50) AND BASS_SampleLoad (cached PCM buffers so
//     SFX / looping ambients play with 0 decode latency).
//   - True 3D stereo panning & distance rolloff for BASS_Set3DFactors,
//     BASS_Set3DPosition, BASS_ChannelSet3DPosition, BASS_Apply3D.
//   - BASS 2.1 Windows ABI: __stdcall.

#define WW_MAX_SAMPLES  512
#define WW_MAX_VOICES   128
#define BASS_SAMPLE_LOOP 4u

typedef struct {
    bool used;
    int16_t* pcm;
    uint32_t frames;
    uint32_t channels;
    uint32_t sample_rate;
    bool loop;
    bool is_3d;
} WWBassSample;

typedef struct {
    bool used;
    bool playing;
    bool is_stream;
    bool loop;
    bool is_3d;
    int sample_idx;        // index into samples[] (or owned pcm if stream)
    int16_t* stream_pcm;
    uint32_t frames;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t play_pos;     // current frame cursor
    float volume;          // 0.0 .. 1.0 (BASS 0..100)
    float pan;             // -1.0 .. 1.0 (BASS -100..100)
    float pos3d[3];
    float eff_vol;         // computed after 3D rolloff
    float eff_pan;         // computed after 3D pan
} WWBassVoice;

typedef struct {
    ma_device device;
    bool device_started;
    bool bass_initialized;
    bool headless_null;
    pthread_mutex_t lock;
    pthread_mutex_t device_lock;
    WWBassSample samples[WW_MAX_SAMPLES];
    WWBassVoice voices[WW_MAX_VOICES];
    float listener_pos[3];
    float dist_factor;
    float rolloff;
    float doppler;
    atomic_bool muted;
    atomic_bool paused;
} WWBassState;

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

static bool decode_ogg_or_wav(const uint8_t* data, size_t size, int16_t** out_pcm,
                              uint32_t* out_frames, uint32_t* out_ch, uint32_t* out_sr) {
    *out_pcm = NULL; *out_frames = 0; *out_ch = 0; *out_sr = 0;
    if (!data || size < 16) return false;
    // Sniff OggS
    if (data[0] == 'O' && data[1] == 'g' && data[2] == 'g' && data[3] == 'S') {
        int ch = 0, sr = 0;
        short* pcm = NULL;
        int frames = stb_vorbis_decode_memory(data, (int)size, &ch, &sr, &pcm);
        if (frames <= 0 || !pcm) {
            if (pcm) free(pcm);
            return false;
        }
        *out_pcm = pcm;
        *out_frames = (uint32_t)frames;
        *out_ch = (uint32_t)ch;
        *out_sr = (uint32_t)sr;
        return true;
    }
    // Fallback WAV via miniaudio decoder
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 0, 0);
    ma_decoder dec;
    if (ma_decoder_init_memory(data, size, &cfg, &dec) != MA_SUCCESS) return false;
    ma_uint64 total = 0;
    ma_decoder_get_length_in_pcm_frames(&dec, &total);
    if (total == 0 || total > 60ull * 48000ull * 10ull) {
        ma_decoder_uninit(&dec);
        return false;
    }
    int16_t* pcm = (int16_t*)malloc((size_t)total * dec.outputChannels * sizeof(int16_t));
    if (!pcm) { ma_decoder_uninit(&dec); return false; }
    ma_uint64 got = 0;
    ma_decoder_read_pcm_frames(&dec, pcm, total, &got);
    *out_pcm = pcm;
    *out_frames = (uint32_t)got;
    *out_ch = dec.outputChannels;
    *out_sr = dec.outputSampleRate;
    ma_decoder_uninit(&dec);
    return got > 0;
}

static void recompute_3d(WWBassState* b) {
    for (int i = 0; i < WW_MAX_VOICES; i++) {
        WWBassVoice* v = &b->voices[i];
        if (!v->used) continue;
        if (!v->is_3d) {
            v->eff_vol = v->volume;
            v->eff_pan = v->pan;
            continue;
        }
        float dx = (v->pos3d[0] - b->listener_pos[0]) * b->dist_factor;
        float dy = (v->pos3d[1] - b->listener_pos[1]) * b->dist_factor;
        float dz = (v->pos3d[2] - b->listener_pos[2]) * b->dist_factor;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        // Smooth inverse-distance attenuation matching Westward town scale
        float atten = 1.0f / (1.0f + dist * 0.0025f * b->rolloff);
        if (atten < 0.05f) atten = 0.05f;
        if (atten > 1.0f) atten = 1.0f;
        float pan = dx * 0.0025f;
        if (pan < -0.85f) pan = -0.85f;
        if (pan > 0.85f) pan = 0.85f;
        v->eff_vol = v->volume * atten;
        v->eff_pan = pan;
    }
}

static void bass_audio_callback(ma_device* dev, void* output, const void* input, ma_uint32 frame_count) {
    (void)input;
    WWBassState* b = (WWBassState*)dev->pUserData;
    int16_t* out = (int16_t*)output;
    memset(out, 0, (size_t)frame_count * 2u * sizeof(int16_t));
    if (!b || atomic_load(&b->muted) || atomic_load(&b->paused)) return;

    float mix[4096 * 2];
    if (frame_count > 4096) frame_count = 4096;
    memset(mix, 0, (size_t)frame_count * 2u * sizeof(float));

    pthread_mutex_lock(&b->lock);
    for (int i = 0; i < WW_MAX_VOICES; i++) {
        WWBassVoice* v = &b->voices[i];
        if (!v->used || !v->playing) continue;
        const int16_t* pcm = v->is_stream ? v->stream_pcm :
                             (v->sample_idx >= 0 ? b->samples[v->sample_idx].pcm : NULL);
        if (!pcm || v->frames == 0) { v->playing = false; continue; }

        float vol = v->eff_vol;
        float pan = v->eff_pan;
        float gL = vol * (pan > 0.0f ? (1.0f - pan) : 1.0f);
        float gR = vol * (pan < 0.0f ? (1.0f + pan) : 1.0f);
        double step = (double)v->sample_rate / 44100.0;
        double pos = (double)v->play_pos;
        uint32_t ch = v->channels;

        for (ma_uint32 f = 0; f < frame_count; f++) {
            uint32_t idx = (uint32_t)pos;
            if (idx >= v->frames) {
                if (v->loop) {
                    pos = fmod(pos, (double)v->frames);
                    idx = (uint32_t)pos;
                } else {
                    v->playing = false;
                    if (!v->is_stream) v->used = false;
                    break;
                }
            }
            float sL = (float)pcm[idx * ch] * (1.0f / 32768.0f);
            float sR = (ch >= 2) ? ((float)pcm[idx * ch + 1] * (1.0f / 32768.0f)) : sL;
            mix[f * 2]     += sL * gL;
            mix[f * 2 + 1] += sR * gR;
            pos += step;
        }
        v->play_pos = (uint32_t)pos;
        if (!v->loop && v->play_pos >= v->frames) {
            v->playing = false;
            if (!v->is_stream) v->used = false;
        }
    }
    pthread_mutex_unlock(&b->lock);

    for (ma_uint32 i = 0; i < frame_count * 2u; i++) {
        float s = mix[i];
        if (s > 1.0f) s = 1.0f;
        if (s < -1.0f) s = -1.0f;
        out[i] = (int16_t)(s * 32767.0f);
    }
}

static void bass_open_device_locked(WWBassState* b) {
    if (!b || b->headless_null || b->device_started) return;
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_s16;
    cfg.playback.channels = 2;
    cfg.sampleRate = 44100;
    cfg.dataCallback = bass_audio_callback;
    cfg.pUserData = b;
    if (ma_device_init(NULL, &cfg, &b->device) == MA_SUCCESS) {
        if (ma_device_start(&b->device) == MA_SUCCESS) {
            b->device_started = true;
        } else {
            ma_device_uninit(&b->device);
        }
    }
}

static void bass_close_device_locked(WWBassState* b) {
    if (!b || !b->device_started) return;
    ma_device_uninit(&b->device);
    b->device_started = false;
}

void ww_bass_init(WWProcess* p) {
    WWBassState* b = (WWBassState*)calloc(1, sizeof(WWBassState));
    p->audio_state = b;
    if (!b) return;
    pthread_mutex_init(&b->lock, NULL);
    pthread_mutex_init(&b->device_lock, NULL);
    b->dist_factor = 1.0f;
    b->rolloff = 1.0f;
    b->doppler = 1.0f;
    b->headless_null = p->headless_fast;
}

void ww_bass_shutdown(WWProcess* p) {
    WWBassState* b = (WWBassState*)p->audio_state;
    if (!b) return;
    pthread_mutex_lock(&b->device_lock);
    bass_close_device_locked(b);
    b->bass_initialized = false;
    pthread_mutex_unlock(&b->device_lock);
    pthread_mutex_lock(&b->lock);
    for (int i = 0; i < WW_MAX_VOICES; i++) {
        if (b->voices[i].used && b->voices[i].is_stream) free(b->voices[i].stream_pcm);
    }
    for (int i = 0; i < WW_MAX_SAMPLES; i++) {
        if (b->samples[i].used) free(b->samples[i].pcm);
    }
    pthread_mutex_unlock(&b->lock);
    pthread_mutex_destroy(&b->lock);
    pthread_mutex_destroy(&b->device_lock);
    free(b);
    p->audio_state = NULL;
}

void ww_bass_set_paused(WWProcess* p, bool paused) {
    WWBassState* b = (WWBassState*)p->audio_state;
    if (!b) return;
    if (paused) {
        // Flip atomic pause flag BEFORE closing audio device so callback immediately outputs silence
        atomic_store(&b->paused, true);
    }
    pthread_mutex_lock(&b->device_lock);
    if (!b->headless_null && b->bass_initialized) {
        if (paused) {
            bass_close_device_locked(b);
        } else {
            bass_open_device_locked(b);
        }
    }
    if (!paused) {
        atomic_store(&b->paused, false);
    }
    pthread_mutex_unlock(&b->device_lock);
}

void ww_bass_set_muted(WWProcess* p, bool muted) {
    WWBassState* b = (WWBassState*)p->audio_state;
    if (b) atomic_store(&b->muted, muted);
}

static uint32_t invoke_bass_fileproc(WWProcess* p, uint32_t proc_va, uint32_t action, uint32_t p1, uint32_t p2, uint32_t user) {
    CpuContext* c = &p->cpu;
    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
    uint32_t saved_esp = c->esp;
    // __stdcall StreamFileProc(action, param1, param2, user)
    push32(c, user);
    push32(c, p2);
    push32(c, p1);
    push32(c, action);
    push32(c, 0x7EFFFF01u);
    recomp_dispatch(c, proc_va);
    uint32_t rv = c->eax;
    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
    c->esp = saved_esp;
    return rv;
}

bool ww_bass_call(WWProcess* p, const char* dll, const char* sym) {
    if (!dll || strcasecmp(dll, "BASS.dll") != 0) return false;
    WWBassState* b = (WWBassState*)p->audio_state;
    CpuContext* c = &p->cpu;

    if (!strcmp(sym, "BASS_Init")) {
        // BASS_Init(device, freq, flags, win, clsid) — 5 args
        pthread_mutex_lock(&b->device_lock);
        b->bass_initialized = true;
        if (!atomic_load(&b->paused) && !p->headless_fast) {
            bass_open_device_locked(b);
        }
        pthread_mutex_unlock(&b->device_lock);
        ret_stdcall(c, 5, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_Free")) {
        pthread_mutex_lock(&b->device_lock);
        bass_close_device_locked(b);
        b->bass_initialized = false;
        pthread_mutex_unlock(&b->device_lock);
        ret_stdcall(c, 0, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_Set3DFactors")) {
        uint32_t d_bits = arg_u32(c, 0), r_bits = arg_u32(c, 1), dop_bits = arg_u32(c, 2);
        float d, r, dop;
        memcpy(&d, &d_bits, 4); memcpy(&r, &r_bits, 4); memcpy(&dop, &dop_bits, 4);
        pthread_mutex_lock(&b->lock);
        if (d > 0.0f) b->dist_factor = d;
        if (r >= 0.0f) b->rolloff = r;
        if (dop >= 0.0f) b->doppler = dop;
        pthread_mutex_unlock(&b->lock);
        ret_stdcall(c, 3, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_Set3DPosition")) {
        uint32_t pos_va = arg_u32(c, 0);
        if (pos_va) {
            pthread_mutex_lock(&b->lock);
            for (int i = 0; i < 3; i++) {
                uint32_t bits = mem_rd32(c->mem, pos_va + (uint32_t)i * 4u);
                memcpy(&b->listener_pos[i], &bits, 4);
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_Apply3D")) {
        pthread_mutex_lock(&b->lock);
        recompute_3d(b);
        pthread_mutex_unlock(&b->lock);
        ret_stdcall(c, 0, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_SampleLoad")) {
        // BASS_SampleLoad(BOOL mem, const void* file, DWORD offset, DWORD length, DWORD max, DWORD flags) — 6 args
        uint32_t is_mem = arg_u32(c, 0);
        uint32_t file_va = arg_u32(c, 1);
        uint32_t offset = arg_u32(c, 2);
        uint32_t length = arg_u32(c, 3);
        uint32_t flags = arg_u32(c, 5);

        uint8_t* raw = NULL;
        size_t sz = 0;
        bool free_raw = false;
        if (is_mem) {
            raw = c->mem + file_va + offset;
            sz = length;
        } else if (file_va) {
            char path[512];
            size_t i = 0;
            while (i + 1 < sizeof(path)) {
                uint8_t ch = mem_rd8(c->mem, file_va + (uint32_t)i);
                if (!ch) break;
                path[i++] = (char)ch;
            }
            path[i] = '\0';
            if (ww_vfs_read_all(p, path, &raw, &sz)) {
                free_raw = true;
                if (offset < sz) {
                    if (length && offset + length <= sz) sz = length;
                    else sz -= offset;
                }
            }
        }

        int16_t* pcm = NULL;
        uint32_t frames = 0, ch = 0, sr = 0;
        bool ok = raw && decode_ogg_or_wav(is_mem ? raw : (raw + offset), sz, &pcm, &frames, &ch, &sr);
        if (free_raw) free(raw);
        if (!ok) { ret_stdcall(c, 6, 0u); return true; }

        pthread_mutex_lock(&b->lock);
        int slot = -1;
        for (int i = 1; i < WW_MAX_SAMPLES; i++) {
            if (!b->samples[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            pthread_mutex_unlock(&b->lock);
            free(pcm);
            ret_stdcall(c, 6, 0u);
            return true;
        }
        b->samples[slot].used = true;
        b->samples[slot].pcm = pcm;
        b->samples[slot].frames = frames;
        b->samples[slot].channels = ch;
        b->samples[slot].sample_rate = sr;
        b->samples[slot].loop = (flags & BASS_SAMPLE_LOOP) != 0;
        b->samples[slot].is_3d = (flags & 0x00000010u) != 0; // BASS_SAMPLE_3D
        pthread_mutex_unlock(&b->lock);
        ret_stdcall(c, 6, 0x00090000u + (uint32_t)slot);
        return true;
    }

    if (!strcmp(sym, "BASS_SampleFree")) {
        uint32_t h = arg_u32(c, 0);
        if (h > 0x00090000u && h < 0x00090000u + WW_MAX_SAMPLES) {
            int idx = (int)(h - 0x00090000u);
            pthread_mutex_lock(&b->lock);
            for (int i = 0; i < WW_MAX_VOICES; i++) {
                if (b->voices[i].used && !b->voices[i].is_stream && b->voices[i].sample_idx == idx) {
                    b->voices[i].used = false;
                    b->voices[i].playing = false;
                }
            }
            if (b->samples[idx].used) {
                free(b->samples[idx].pcm);
                b->samples[idx].pcm = NULL;
                b->samples[idx].used = false;
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_SampleGetChannel")) {
        // BASS_SampleGetChannel(HSAMPLE handle, BOOL onlynew) — 2 args
        uint32_t h = arg_u32(c, 0);
        if (h <= 0x00090000u || h >= 0x00090000u + WW_MAX_SAMPLES) {
            ret_stdcall(c, 2, 0u);
            return true;
        }
        int sidx = (int)(h - 0x00090000u);
        pthread_mutex_lock(&b->lock);
        if (!b->samples[sidx].used) {
            pthread_mutex_unlock(&b->lock);
            ret_stdcall(c, 2, 0u);
            return true;
        }
        int vslot = -1;
        for (int i = 1; i < WW_MAX_VOICES; i++) {
            if (!b->voices[i].used || (!b->voices[i].is_stream && !b->voices[i].playing)) {
                vslot = i;
                break;
            }
        }
        if (vslot < 0) {
            // Steal an active non-stream SFX voice rather than ever clobbering a music stream
            for (int i = 1; i < WW_MAX_VOICES; i++) {
                if (!b->voices[i].is_stream) { vslot = i; break; }
            }
        }
        if (vslot < 0) {
            pthread_mutex_unlock(&b->lock);
            ret_stdcall(c, 2, 0u);
            return true;
        }
        WWBassVoice* v = &b->voices[vslot];
        memset(v, 0, sizeof(*v));
        v->used = true;
        v->is_stream = false;
        v->sample_idx = sidx;
        v->frames = b->samples[sidx].frames;
        v->channels = b->samples[sidx].channels;
        v->sample_rate = b->samples[sidx].sample_rate;
        v->loop = b->samples[sidx].loop;
        v->is_3d = b->samples[sidx].is_3d;
        v->volume = 1.0f;
        v->eff_vol = 1.0f;
        pthread_mutex_unlock(&b->lock);
        ret_stdcall(c, 2, 0x000A0000u + (uint32_t)vslot);
        return true;
    }

    if (!strcmp(sym, "BASS_StreamCreateFileUser")) {
        // BASS 2.1: HSTREAM BASS_StreamCreateFileUser(BOOL buffered, DWORD flags, STREAMFILEPROC *proc, DWORD user) — 4 args
        uint32_t flags = arg_u32(c, 1);
        uint32_t proc_va = arg_u32(c, 2);
        uint32_t user = arg_u32(c, 3);
        if (!proc_va) { ret_stdcall(c, 4, 0u); return true; }

        // BASS 2.1 STREAMFILEPROC actions: 3=BASS_FILE_LEN, 1=BASS_FILE_READ
        uint32_t total_len = invoke_bass_fileproc(p, proc_va, 3u, 0u, 0u, user);
        if (total_len == 0 || total_len > 32 * 1024 * 1024) {
            ret_stdcall(c, 4, 0u);
            return true;
        }
        uint32_t tmp_va = ww_heap_alloc(p, total_len, false);
        if (!tmp_va) { ret_stdcall(c, 4, 0u); return true; }
        uint32_t got = invoke_bass_fileproc(p, proc_va, 1u, total_len, tmp_va, user);
        int16_t* pcm = NULL;
        uint32_t frames = 0, ch = 0, sr = 0;
        bool ok = (got > 0) && decode_ogg_or_wav(c->mem + tmp_va, got, &pcm, &frames, &ch, &sr);
        ww_heap_free(p, tmp_va);
        if (!ok) { ret_stdcall(c, 4, 0u); return true; }

        pthread_mutex_lock(&b->lock);
        int vslot = -1;
        for (int i = 1; i < WW_MAX_VOICES; i++) {
            if (!b->voices[i].used || (!b->voices[i].is_stream && !b->voices[i].playing)) {
                vslot = i;
                break;
            }
        }
        if (vslot < 0) {
            // Reclaim any non-stream slot so music/dialog streams never fail after heavy combat SFX
            for (int i = 1; i < WW_MAX_VOICES; i++) {
                if (!b->voices[i].is_stream) { vslot = i; break; }
            }
        }
        if (vslot < 0) {
            pthread_mutex_unlock(&b->lock);
            free(pcm);
            ret_stdcall(c, 4, 0u);
            return true;
        }
        WWBassVoice* v = &b->voices[vslot];
        memset(v, 0, sizeof(*v));
        v->used = true;
        v->is_stream = true;
        v->sample_idx = -1;
        v->stream_pcm = pcm;
        v->frames = frames;
        v->channels = ch;
        v->sample_rate = sr;
        v->loop = (flags & BASS_SAMPLE_LOOP) != 0;
        v->volume = 1.0f;
        v->eff_vol = 1.0f;
        pthread_mutex_unlock(&b->lock);
        ret_stdcall(c, 4, 0x000A0000u + (uint32_t)vslot);
        return true;
    }

    if (!strcmp(sym, "BASS_StreamFree")) {
        uint32_t h = arg_u32(c, 0);
        if (h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used && b->voices[idx].is_stream) {
                free(b->voices[idx].stream_pcm);
                b->voices[idx].stream_pcm = NULL;
                b->voices[idx].used = false;
                b->voices[idx].playing = false;
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_ChannelPlay")) {
        uint32_t h = arg_u32(c, 0);
        uint32_t restart = arg_u32(c, 1);
        if (h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used) {
                if (restart) b->voices[idx].play_pos = 0;
                b->voices[idx].playing = true;
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_ChannelStop")) {
        uint32_t h = arg_u32(c, 0);
        if (h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used) b->voices[idx].playing = false;
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_ChannelIsActive")) {
        uint32_t h = arg_u32(c, 0);
        uint32_t active = 0u;
        if (h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used && b->voices[idx].playing) active = 1u; // BASS_ACTIVE_PLAYING
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 1, active);
        return true;
    }

    if (!strcmp(sym, "BASS_ChannelSetAttributes")) {
        // BASS_ChannelSetAttributes(handle, int freq, int volume, int pan) — 4 args
        uint32_t h = arg_u32(c, 0);
        int32_t vol = (int32_t)arg_u32(c, 2);
        int32_t pan = (int32_t)arg_u32(c, 3);
        if (h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used) {
                if (vol >= 0 && vol <= 100) b->voices[idx].volume = (float)vol * 0.01f;
                if (pan >= -100 && pan <= 100) b->voices[idx].pan = (float)pan * 0.01f;
                if (!b->voices[idx].is_3d) {
                    b->voices[idx].eff_vol = b->voices[idx].volume;
                    b->voices[idx].eff_pan = b->voices[idx].pan;
                }
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }

    if (!strcmp(sym, "BASS_ChannelSet3DPosition")) {
        // BASS_ChannelSet3DPosition(handle, const BASS_3DVECTOR* pos, const BASS_3DVECTOR* orient, const BASS_3DVECTOR* vel) — 4 args
        uint32_t h = arg_u32(c, 0);
        uint32_t pos_va = arg_u32(c, 1);
        if (pos_va && h > 0x000A0000u && h < 0x000A0000u + WW_MAX_VOICES) {
            int idx = (int)(h - 0x000A0000u);
            pthread_mutex_lock(&b->lock);
            if (b->voices[idx].used) {
                b->voices[idx].is_3d = true;
                for (int i = 0; i < 3; i++) {
                    uint32_t bits = mem_rd32(c->mem, pos_va + (uint32_t)i * 4u);
                    memcpy(&b->voices[idx].pos3d[i], &bits, 4);
                }
            }
            pthread_mutex_unlock(&b->lock);
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }

    return false;
}
