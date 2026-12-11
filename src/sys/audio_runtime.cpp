/*
 * audio_runtime.cpp — AIML audio namespace (44.2)
 * Uses miniaudio (single-header) — MINIAUDIO_IMPLEMENTATION defined here ONLY.
 */

/* ── miniaudio single-header implementation ──────────────────────────────── */
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_GENERATION         /* no synthesizers needed */
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "../vendor/miniaudio_third_party.h"

#include "audio_runtime.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cmath>

/* ── Internal structs ─────────────────────────────────────────────────────── */

namespace {
struct AimlAudioEngine {
    ma_engine engine;
    bool      initialized;
};

struct AimlAudioSound {
    ma_sound sound;
    bool     initialized;
};

struct AimlAudioGroup {
    ma_sound_group group;
    bool           initialized;
};

/* ── Global engine state ─────────────────────────────────────────────────── */

static AimlAudioEngine g_audio = {};

static void aiml_audio_ensure_init() {
    if (g_audio.initialized) { return; }
    ma_engine_config cfg = ma_engine_config_init();
    const ma_result r = ma_engine_init(&cfg, &g_audio.engine);
    if (r != MA_SUCCESS) {
        aiml::rt::file_print(stderr, "[audio] ma_engine_init failed: %d\n", static_cast<int>(r));
        return;
    }
    g_audio.initialized = true;
}
}  // namespace

/* ── Engine lifecycle ─────────────────────────────────────────────────────── */

void aiml_audio_init(void) {
    aiml_audio_ensure_init();
}

void aiml_audio_shutdown(void) {
    if (g_audio.initialized) {
        ma_engine_uninit(&g_audio.engine);
        g_audio.initialized = false;
    }
}

void aiml_audio_set_volume(float32_t v) {
    aiml_audio_ensure_init();
    static_cast<void>(ma_engine_set_volume(&g_audio.engine, v));
}

/* ── Load ─────────────────────────────────────────────────────────────────── */

void* aiml_audio_load(const char* path) {
    aiml_audio_ensure_init();
    void* ret_val{};
    if (path == nullptr) {
        ret_val = nullptr;
    } else {
        AimlAudioSound* const s = static_cast<AimlAudioSound*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlAudioSound)));
        if (s == nullptr) {
            ret_val = nullptr;
        } else {
            const ma_result r = ma_sound_init_from_file(&g_audio.engine, path,
                                                  MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                  nullptr, nullptr, &s->sound);
            if (r != MA_SUCCESS) {
                aiml::rt::file_print(stderr, "[audio] load('%s') failed: %d\n", path, static_cast<int>(r));
                aiml::rt::mem_release(s);
                ret_val = nullptr;
            } else {
                s->initialized = true;
                ret_val = s;
            }
        }
    }
    return ret_val;
}

void* aiml_audio_load_stream(const char* path) {
    aiml_audio_ensure_init();
    void* ret_val{};
    if (path == nullptr) {
        ret_val = nullptr;
    } else {
        AimlAudioSound* const s = static_cast<AimlAudioSound*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlAudioSound)));
        if (s == nullptr) {
            ret_val = nullptr;
        } else {
            /* streaming: no MA_SOUND_FLAG_DECODE — decode on the fly */
            const ma_result r = ma_sound_init_from_file(&g_audio.engine, path,
                                                  MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                  nullptr, nullptr, &s->sound);
            if (r != MA_SUCCESS) {
                aiml::rt::file_print(stderr, "[audio] load_stream('%s') failed: %d\n", path, static_cast<int>(r));
                aiml::rt::mem_release(s);
                ret_val = nullptr;
            } else {
                s->initialized = true;
                ret_val = s;
            }
        }
    }
    return ret_val;
}

/* ── Groups ───────────────────────────────────────────────────────────────── */

void* aiml_audio_create_group(void) {
    aiml_audio_ensure_init();
    AimlAudioGroup* const g = static_cast<AimlAudioGroup*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlAudioGroup)));
    void* ret_val{};
    if (g == nullptr) {
        ret_val = nullptr;
    } else {
        const ma_result r = ma_sound_group_init(&g_audio.engine, 0, nullptr, &g->group);
        if (r != MA_SUCCESS) {
            aiml::rt::file_print(stderr, "[audio] create_group failed: %d\n", static_cast<int>(r));
            aiml::rt::mem_release(g);
            ret_val = nullptr;
        } else {
            g->initialized = true;
            ret_val = g;
        }
    }
    return ret_val;
}

/* ── audio_sound: helpers ─────────────────────────────────────────────────── */

namespace {
static inline AimlAudioSound* snd(void* p) { return static_cast<AimlAudioSound*>(p); }
static inline bool snd_ok(void* p) { return p != nullptr && snd(p)->initialized; }
}  // namespace

/* ── audio_sound: playback control ───────────────────────────────────────── */

void aiml_audio_sound_play(void* p) {
    if (snd_ok(p)) {
        static_cast<void>(ma_sound_start(&snd(p)->sound));
    }
}

void aiml_audio_sound_pause(void* p) {
    if (snd_ok(p)) {
        static_cast<void>(ma_sound_stop(&snd(p)->sound));
    }
}

void aiml_audio_sound_stop(void* p) {
    if (snd_ok(p)) {
        static_cast<void>(ma_sound_stop(&snd(p)->sound));
        static_cast<void>(ma_sound_seek_to_pcm_frame(&snd(p)->sound, 0));
    }
}

void aiml_audio_sound_set_loop(void* p, int32_t on) {
    if (snd_ok(p)) {
        ma_sound_set_looping(&snd(p)->sound, on != 0 ? MA_TRUE : MA_FALSE);
    }
}

void aiml_audio_sound_set_volume(void* p, float32_t v) {
    if (snd_ok(p)) {
        ma_sound_set_volume(&snd(p)->sound, v);
    }
}

void aiml_audio_sound_set_pitch(void* p, float32_t pitch) {
    if (snd_ok(p)) {
        ma_sound_set_pitch(&snd(p)->sound, pitch);
    }
}

void aiml_audio_sound_set_pan(void* p, float32_t pan) {
    if (snd_ok(p)) {
        ma_sound_set_pan(&snd(p)->sound, pan);
    }
}

void aiml_audio_sound_seek(void* p, float32_t seconds) {
    if (snd_ok(p)) {
        const ma_uint32 srate = ma_engine_get_sample_rate(&g_audio.engine);
        const ma_uint64 frame = static_cast<ma_uint64>((seconds * static_cast<float>(srate)));
        static_cast<void>(ma_sound_seek_to_pcm_frame(&snd(p)->sound, frame));
    }
}

void aiml_audio_sound_free(void* p) {
    if (snd_ok(p)) {
        ma_sound_uninit(&snd(p)->sound);
        aiml::rt::mem_release(p);
    }
}

/* ── audio_sound: state queries ───────────────────────────────────────────── */

int32_t aiml_audio_sound_is_playing(void* p) {
    int32_t ret_val = 0;
    if (snd_ok(p)) {
        ret_val = ma_sound_is_playing(&snd(p)->sound) ? 1 : 0;
    }
    return ret_val;
}

int32_t aiml_audio_sound_is_finished(void* p) {
    int32_t ret_val = 1;
    if (snd_ok(p)) {
        ret_val = ma_sound_at_end(&snd(p)->sound) ? 1 : 0;
    }
    return ret_val;
}

float32_t aiml_audio_sound_duration(void* p) {
    float32_t ret_val = 0.0F;
    if (snd_ok(p)) {
        float32_t dur = 0.0F;
        if (!(ma_sound_get_length_in_seconds(&snd(p)->sound, &dur) != MA_SUCCESS)) {
            ret_val = dur;
        }
    }
    return ret_val;
}

float32_t aiml_audio_sound_position(void* p) {
    float32_t ret_val = 0.0F;
    if (snd_ok(p)) {
        float32_t pos = 0.0F;
        if (!(ma_sound_get_cursor_in_seconds(&snd(p)->sound, &pos) != MA_SUCCESS)) {
            ret_val = pos;
        }
    }
    return ret_val;
}

/* ── audio_sound: group assignment ───────────────────────────────────────── */

void aiml_audio_sound_set_group(void* p, void* grp) {
    if (snd_ok(p)) {
        AimlAudioGroup* const g = static_cast<AimlAudioGroup*>(grp);
        if (g != nullptr && g->initialized) {
            /* miniaudio: attach node to group */
            static_cast<void>(ma_node_attach_output_bus(&snd(p)->sound, 0, &g->group, 0));
        }
    }
}

/* ── audio_sound: 3D positional ───────────────────────────────────────────── */

void aiml_audio_sound_set_position(void* p, float32_t x, float32_t y, float32_t z) {
    if (snd_ok(p)) {
        ma_sound_set_position(&snd(p)->sound, x, y, z);
    }
}

void aiml_audio_sound_set_velocity(void* p, float32_t x, float32_t y, float32_t z) {
    if (snd_ok(p)) {
        ma_sound_set_velocity(&snd(p)->sound, x, y, z);
    }
}

void aiml_audio_sound_set_attenuation(void* p, const char* model, float32_t min_dist, float32_t max_dist) {
    if (snd_ok(p)) {
        ma_attenuation_model m = ma_attenuation_model_linear;
        if (model != nullptr) {
            if (aiml::rt::str_compare(model, "inverse")     == 0) { m = ma_attenuation_model_inverse; }
            else if (aiml::rt::str_compare(model, "exponential") == 0) { m = ma_attenuation_model_exponential; } else {
                // No other case.
            }
            /* "linear" is default */
        }
        ma_sound_set_attenuation_model(&snd(p)->sound, m);
        ma_sound_set_min_distance(&snd(p)->sound, min_dist);
        ma_sound_set_max_distance(&snd(p)->sound, max_dist);
    }
}

void aiml_audio_sound_set_spatialization(void* p, int32_t on) {
    if (snd_ok(p)) {
        ma_sound_set_spatialization_enabled(&snd(p)->sound, on != 0 ? MA_TRUE : MA_FALSE);
    }
}

void aiml_audio_sound_set_directional_attenuation(void* p, float32_t factor) {
    if (snd_ok(p)) {
        ma_sound_set_directional_attenuation_factor(&snd(p)->sound, factor);
    }
}

/* ── audio_group methods ──────────────────────────────────────────────────── */

static inline AimlAudioGroup* grp(void* p) { return static_cast<AimlAudioGroup*>(p); }
namespace {
static inline bool grp_ok(void* p) { return p != nullptr && grp(p)->initialized; }
}  // namespace

void aiml_audio_group_set_volume(void* p, float32_t v) {
    if (grp_ok(p)) {
        ma_sound_group_set_volume(&grp(p)->group, v);
    }
}

void aiml_audio_group_pause_all(void* p) {
    if (grp_ok(p)) {
        static_cast<void>(ma_sound_group_stop(&grp(p)->group));
    }
}

void aiml_audio_group_resume_all(void* p) {
    if (grp_ok(p)) {
        static_cast<void>(ma_sound_group_start(&grp(p)->group));
    }
}

void aiml_audio_group_stop_all(void* p) {
    if (grp_ok(p)) {
        static_cast<void>(ma_sound_group_stop(&grp(p)->group));
    }
}

/* ── 3D Listener ─────────────────────────────────────────────────────────── */

void aiml_audio_set_listener(float32_t px, float32_t py, float32_t pz,
                              float32_t fx, float32_t fy, float32_t fz,
                              float32_t ux, float32_t uy, float32_t uz) {
    aiml_audio_ensure_init();
    ma_engine_listener_set_position  (&g_audio.engine, 0, px, py, pz);
    ma_engine_listener_set_direction (&g_audio.engine, 0, fx, fy, fz);
    ma_engine_listener_set_world_up  (&g_audio.engine, 0, ux, uy, uz);
}

void aiml_audio_set_listener_velocity(float32_t vx, float32_t vy, float32_t vz) {
    aiml_audio_ensure_init();
    ma_engine_listener_set_velocity(&g_audio.engine, 0, vx, vy, vz);
}
