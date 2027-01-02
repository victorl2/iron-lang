/* Real raylib streams and processors, driven by miniaudio's null device. */
#include "stdlib/iron_raylib.h"
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

enum { workers = 4 };
static pthread_barrier_t barrier;

typedef struct {
    struct Iron_Sound sound;
    struct Iron_Music music;
    struct Iron_AudioStream stream;
    atomic_int calls[3];
} Worker;

/* What a closure captured, as the compiler lays it out: freed with the last
 * share of it (#3455). */
typedef struct {
    atomic_int *calls;
} Env;
static atomic_int live_envs;

static void drop_env(void *env) {
    atomic_fetch_sub(&live_envs, 1);
    iron_closure_env_free(env);
}

static void callback(void *env, void *buffer, unsigned frames) {
    atomic_int *calls = ((Env *)env)->calls;
    int count = Iron_audio_active_slot_count();
    assert(count >= 0 && count <= 16);
    memset(buffer, 0, frames * 2 * sizeof(float));
    atomic_fetch_add(calls, 1);
}

static Iron_Closure closure(atomic_int *calls) {
    Env *env = iron_closure_env_alloc(sizeof(Env), drop_env);
    env->calls = calls;
    atomic_fetch_add(&live_envs, 1);
    Iron_Closure cb = { .env = env };
    void (*fn)(void *, void *, unsigned) = callback;
    memcpy(&cb.fn, &fn, sizeof(fn));
    return cb;
}

/* As a program does with a function literal: its share ends with the call. */
static void set_callback(const struct Iron_AudioStream *stream, atomic_int *calls) {
    Iron_Closure cb = closure(calls);
    Iron_audiostream_set_callback(*stream, cb);
    iron_closure_release(cb);
}

static void attach_processor(const struct Iron_AudioStream *stream, atomic_int *calls) {
    Iron_Closure cb = closure(calls);
    Iron_audiostream_attach_processor(*stream, cb);
    iron_closure_release(cb);
}

static void attach_mixed_processor(atomic_int *calls) {
    Iron_Closure cb = closure(calls);
    Iron_audio_attach_mixed_processor(cb);
    iron_closure_release(cb);
}

/* Between two looks at a condition that another thread makes true. */
static void poll_again(void) {
    nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
}

static void *run(void *arg) {
    Worker *w = arg;
    pthread_barrier_wait(&barrier);
    set_callback(&w->stream, &w->calls[0]);
    attach_processor(&w->stream, &w->calls[1]);
    attach_mixed_processor(&w->calls[2]);
    Iron_audiostream_play(w->stream);

    for (int i = 0; i < 4; i++)
        assert(Iron_sound__play(w->sound));
    pthread_barrier_wait(&barrier);
    assert(Iron_audio_active_slot_count() == 16);
    assert(!Iron_music__play(w->music));
    assert(Iron_raylibfailure__code() == 13);  /* NoFreeSlot */
    pthread_barrier_wait(&barrier);
    Iron_audio_detach_all();

    /* Detach and stop can overlap play on another thread's handles. */
    for (int i = 0; i < 200; i++) {
        assert(Iron_sound__play(w->sound));
        assert(Iron_music__play(w->music));
        if (i % 7 == 0) Iron_audio_detach_all();
        Iron_music_stop(w->music);
        Iron_sound_stop(w->sound);
    }
    for (int i = 0; i < 3; i++) {
        while (atomic_load(&w->calls[i]) == 0)
            poll_again();
    }
    pthread_barrier_wait(&barrier);
    Iron_audio_detach_mixed_processor();
    Iron_audiostream_detach_processor(w->stream);
    return NULL;
}

/* A sound or music that is unloaded, and a device that is closed, leave
 * nothing in the play registry: detach_all stops each entry through the
 * copy stored at play, whose buffer the unload freed (#1923). */
static void unload_leaves_registry(struct Iron_Wave *wave, Iron_String music_path) {
    struct Iron_Sound sound = Iron_sound__from_wave(wave);
    for (int i = 0; i < 3; i++)
        assert(Iron_sound__play(sound));
    assert(Iron_audio_active_slot_count() == 3);
    /* One stop ends every play of the sound. */
    Iron_sound_stop(sound);
    assert(Iron_audio_active_slot_count() == 0);
    for (int i = 0; i < 3; i++)
        assert(Iron_sound__play(sound));
    Iron_sound_unload(sound);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    sound = Iron_sound__from_wave(wave);
    struct Iron_Sound alias = Iron_sound__alias(sound);
    assert(Iron_sound__play(alias));
    assert(Iron_sound__play(sound));
    Iron_sound_unload_alias(alias);
    assert(Iron_audio_active_slot_count() == 1);
    Iron_sound_unload(sound);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    struct Iron_Music music = Iron_music__load(music_path);
    assert(Iron_music_is_valid(music));
    assert(Iron_music__play(music));
    assert(Iron_audio_active_slot_count() == 1);
    Iron_music_unload(music);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    /* Unload, then load: the registry is full of sounds that are gone unless
     * each left it, and a play would report NoFreeSlot. */
    for (int i = 0; i < 40; i++) {
        sound = Iron_sound__from_wave(wave);
        assert(Iron_sound__play(sound));
        Iron_sound_unload(sound);
    }
    assert(Iron_audio_active_slot_count() == 0);

    sound = Iron_sound__from_wave(wave);
    assert(Iron_sound__play(sound));
    Iron_audio_close();
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();
    Iron_audio__init();
    assert(Iron_audio_is_ready());
    Iron_sound_unload(sound);
    Iron_audio_detach_all();
}

/* A play that ended by itself gives its slot to the next one that needs it;
 * one that is paused has not ended (#1924). */
static void ended_plays_leave_room(struct Iron_Wave *brief, struct Iron_Wave *lasting) {
    struct Iron_Sound sound = Iron_sound__from_wave(brief);
    struct Iron_Sound paused = Iron_sound__from_wave(lasting);
    /* Loaded once and before the first play: a machine that takes long to
     * convert the sound has not let the first ones end by then. */
    struct Iron_Sound others[15];
    for (int i = 0; i < 15; i++) others[i] = Iron_sound__alias(paused);
    assert(Iron_sound__play(paused));
    Iron_sound_pause(paused);
    for (int i = 0; i < 40; i++) {
        assert(Iron_sound__play(sound));
        while (Iron_sound_is_playing(sound)) poll_again();
    }
    /* 15 more plays go on beside the paused one, and there is no 17th. */
    for (int i = 0; i < 15; i++)
        assert(Iron_sound__play(others[i]));
    assert(Iron_audio_active_slot_count() == 16);
    assert(!Iron_sound__play(sound));
    assert(Iron_raylibfailure__code() == 13);  /* NoFreeSlot */
    Iron_sound_resume(paused);
    assert(Iron_sound_is_playing(paused));
    assert(!Iron_sound__play(sound));
    Iron_sound_stop(paused);
    assert(Iron_sound__play(sound));
    for (int i = 0; i < 15; i++) Iron_sound_unload_alias(others[i]);
    Iron_sound_unload(paused);
    Iron_sound_unload(sound);
    assert(Iron_audio_active_slot_count() == 0);
}

/* Every callback that is registered is called, however many there are. */
static void many_callbacks(void) {
    enum { many = 40 };
    static atomic_int calls[3][many];
    struct Iron_AudioStream none = {0}, streams[many];
    for (int i = 0; i < many; i++) {
        streams[i] = Iron_audiostream__load(44100, 32, 2);
        assert(Iron_audiostream_is_valid(streams[i]));
        set_callback(&streams[i], &calls[0][i]);
        attach_processor(&streams[0], &calls[1][i]);
        attach_mixed_processor(&calls[2][i]);
        Iron_audiostream_play(streams[i]);
    }
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < many; i++)
            while (atomic_load(&calls[k][i]) == 0) poll_again();
    /* One detach ends all the processors, and leaves the stream's callback. */
    Iron_audio_detach_mixed_processor();
    Iron_audiostream_detach_processor(streams[0]);
    int before[3][many];
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < many; i++) before[k][i] = atomic_load(&calls[k][i]);
    for (int i = 0; i < many; i++)
        while (atomic_load(&calls[0][i]) == before[0][i]) poll_again();
    for (int k = 1; k < 3; k++)
        for (int i = 0; i < many; i++) assert(atomic_load(&calls[k][i]) == before[k][i]);
    /* The processors gave back what they captured; a callback does when
     * another one takes its place, and what is left goes with the stream. */
    assert(atomic_load(&live_envs) == many);
    set_callback(&streams[1], &calls[0][1]);
    assert(atomic_load(&live_envs) == many);
    attach_processor(&streams[1], &calls[1][1]);
    assert(atomic_load(&live_envs) == many + 1);
    for (int i = 0; i < many; i++) Iron_audiostream_unload(streams[i]);
    assert(atomic_load(&live_envs) == 0);
    /* Nothing is kept for a stream that did not load. */
    set_callback(&none, &calls[0][0]);
    attach_processor(&none, &calls[1][0]);
    assert(atomic_load(&live_envs) == 0);
}

/* One music, one sound and one stream that every thread uses: each call
 * moves the decoder or the samples that another call reads (#4177). */
static Worker common;

static void *use_common(void *arg) {
    float samples[128] = {0};
    Iron_List_float data = {.items = samples, .count = 128, .capacity = 128};
    int turn = (int)(intptr_t)arg;
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < 300; i++) {
        switch ((i + turn) % 4) {
            case 0: (void)Iron_music__play(common.music); break;
            case 1: Iron_music_seek(common.music, 0.01f * (float)(i % 5)); break;
            case 2: assert(Iron_music_get_time_played(common.music) >= 0.0f); break;
            default: if (i % 16 == 3) Iron_music_stop(common.music); break;
        }
        Iron_music_update(common.music);
        Iron_sound_update(common.sound, data, 32);
        (void)Iron_sound__play(common.sound);
        Iron_sound_set_volume(common.sound, 0.5f);
        Iron_audiostream_update(common.stream, data, 16);
        Iron_audiostream_set_pan(common.stream, 0.5f);
        (void)Iron_audiostream_is_processed(common.stream);
    }
    return NULL;
}

static void threads_share_one(struct Iron_Wave *wave, Iron_String music_path) {
    pthread_t threads[workers];
    common.sound = Iron_sound__from_wave(wave);
    common.music = Iron_music__load(music_path);
    common.stream = Iron_audiostream__load(44100, 32, 2);
    Iron_audiostream_play(common.stream);
    pthread_barrier_init(&barrier, NULL, workers);
    for (int i = 0; i < workers; i++)
        assert(pthread_create(&threads[i], NULL, use_common, (void *)(intptr_t)i) == 0);
    for (int i = 0; i < workers; i++) pthread_join(threads[i], NULL);
    pthread_barrier_destroy(&barrier);
    Iron_audiostream_unload(common.stream);
    Iron_music_unload(common.music);
    Iron_sound_unload(common.sound);
    assert(Iron_audio_active_slot_count() == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    Iron_String music_path = iron_string_from_cstr(argv[1], strlen(argv[1]));
    unsigned char samples[128] = {0};
    struct Iron_Wave wave = {.frameCount = 128, .sampleRate = 8000, .sampleSize = 8, .channels = 1, ._data = samples};
    /* Two minutes: still playing when the test looks, on any machine. */
    static unsigned char silence[8000 * 120];
    memset(silence, 128, sizeof(silence));
    struct Iron_Wave lasting = {.frameCount = sizeof(silence), .sampleRate = 8000, .sampleSize = 8, .channels = 1, ._data = silence};
    Worker w[workers] = {0};
    pthread_t threads[workers];
    Iron_audio__init();
    assert(Iron_audio_is_ready());
    unload_leaves_registry(&wave, music_path);
    ended_plays_leave_room(&wave, &lasting);
    many_callbacks();
    threads_share_one(&wave, music_path);
    pthread_barrier_init(&barrier, NULL, workers);
    for (int i = 0; i < workers; i++) {
        w[i].sound = Iron_sound__from_wave(&lasting);
        w[i].music = Iron_music__load(music_path);
        w[i].stream = Iron_audiostream__load(44100, 32, 2);
        assert(Iron_sound_is_valid(w[i].sound) && Iron_music_is_valid(w[i].music));
        assert(Iron_audiostream_is_valid(w[i].stream));
        assert(pthread_create(&threads[i], NULL, run, &w[i]) == 0);
    }
    for (int i = 0; i < workers; i++) pthread_join(threads[i], NULL);
    assert(Iron_audio_active_slot_count() == 0);
    for (int i = 0; i < workers; i++) {
        Iron_audiostream_unload(w[i].stream);
        Iron_music_unload(w[i].music);
        Iron_sound_unload(w[i].sound);
    }
    assert(atomic_load(&live_envs) == 0);
    iron_string_release(&music_path);
    pthread_barrier_destroy(&barrier);
    Iron_audio_close();
    return 0;
}
