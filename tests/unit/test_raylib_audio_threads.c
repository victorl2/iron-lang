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

static void callback(void *env, void *buffer, unsigned frames) {
    atomic_int *calls = env;
    int count = Iron_audio_active_slot_count();
    assert(count >= 0 && count <= 16);
    memset(buffer, 0, frames * 2 * sizeof(float));
    atomic_fetch_add(calls, 1);
}

static Iron_Closure closure(atomic_int *calls) {
    Iron_Closure cb = { .env = calls };
    void (*fn)(void *, void *, unsigned) = callback;
    memcpy(&cb.fn, &fn, sizeof(fn));
    return cb;
}

static void *run(void *arg) {
    Worker *w = arg;
    pthread_barrier_wait(&barrier);
    Iron_audiostream_set_callback((struct Iron_AudioStream){0}, &w->stream, closure(&w->calls[0]));
    Iron_audiostream_attach_processor((struct Iron_AudioStream){0}, &w->stream, closure(&w->calls[1]));
    Iron_audio_attach_mixed_processor(closure(&w->calls[2]));
    Iron_audiostream_play(w->stream);

    for (int i = 0; i < 4; i++)
        assert(Iron_sound_play(w->sound).tag == Iron_Result_void_AudioError_TAG_Ok);
    pthread_barrier_wait(&barrier);
    assert(Iron_audio_active_slot_count() == 16);
    Iron_Result_void_AudioError full = Iron_music_play(w->music);
    assert(full.tag == Iron_Result_void_AudioError_TAG_Err);
    assert(full.data.Err._0 == Iron_AudioError_NoFreeSlot);
    pthread_barrier_wait(&barrier);
    Iron_audio_detach_all();

    /* Detach and stop can overlap play on another thread's handles. */
    for (int i = 0; i < 200; i++) {
        assert(Iron_sound_play(w->sound).tag == Iron_Result_void_AudioError_TAG_Ok);
        assert(Iron_music_play(w->music).tag == Iron_Result_void_AudioError_TAG_Ok);
        if (i % 7 == 0) Iron_audio_detach_all();
        Iron_music_stop(w->music);
        Iron_sound_stop(w->sound);
    }
    for (int i = 0; i < 3; i++) {
        while (atomic_load(&w->calls[i]) == 0)
            nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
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
    struct Iron_Sound none = {0};
    struct Iron_Sound sound = Iron_sound_from_wave(none, wave);
    for (int i = 0; i < 3; i++)
        assert(Iron_sound_play(sound).tag == Iron_Result_void_AudioError_TAG_Ok);
    assert(Iron_audio_active_slot_count() == 3);
    /* One stop ends every play of the sound. */
    Iron_sound_stop(sound);
    assert(Iron_audio_active_slot_count() == 0);
    for (int i = 0; i < 3; i++)
        assert(Iron_sound_play(sound).tag == Iron_Result_void_AudioError_TAG_Ok);
    Iron_sound_unload(sound);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    sound = Iron_sound_from_wave(none, wave);
    struct Iron_Sound alias = Iron_sound_alias(sound);
    assert(Iron_sound_play(alias).tag == Iron_Result_void_AudioError_TAG_Ok);
    assert(Iron_sound_play(sound).tag == Iron_Result_void_AudioError_TAG_Ok);
    Iron_sound_unload_alias(alias);
    assert(Iron_audio_active_slot_count() == 1);
    Iron_sound_unload(sound);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    struct Iron_Music music = Iron_music_load((struct Iron_Music){0}, music_path);
    assert(Iron_music_is_valid(music));
    assert(Iron_music_play(music).tag == Iron_Result_void_AudioError_TAG_Ok);
    assert(Iron_audio_active_slot_count() == 1);
    Iron_music_unload(music);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();

    /* Unload, then load: the registry is full of sounds that are gone unless
     * each left it, and a play would report NoFreeSlot. */
    for (int i = 0; i < 40; i++) {
        sound = Iron_sound_from_wave(none, wave);
        assert(Iron_sound_play(sound).tag == Iron_Result_void_AudioError_TAG_Ok);
        Iron_sound_unload(sound);
    }
    assert(Iron_audio_active_slot_count() == 0);

    sound = Iron_sound_from_wave(none, wave);
    assert(Iron_sound_play(sound).tag == Iron_Result_void_AudioError_TAG_Ok);
    Iron_audio_close();
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();
    Iron_audio_init();
    assert(Iron_audio_is_ready());
    Iron_sound_unload(sound);
    Iron_audio_detach_all();
}

int main(int argc, char **argv) {
    assert(argc == 2);
    Iron_String music_path = iron_string_from_cstr(argv[1], strlen(argv[1]));
    unsigned char samples[128] = {0};
    struct Iron_Wave wave = {.frameCount = 128, .sampleRate = 8000, .sampleSize = 8, .channels = 1, ._data = samples};
    Worker w[workers] = {0};
    pthread_t threads[workers];
    Iron_audio_init();
    assert(Iron_audio_is_ready());
    unload_leaves_registry(&wave, music_path);
    pthread_barrier_init(&barrier, NULL, workers);
    for (int i = 0; i < workers; i++) {
        w[i].sound = Iron_sound_from_wave((struct Iron_Sound){0}, &wave);
        w[i].music = Iron_music_load((struct Iron_Music){0}, music_path);
        w[i].stream = Iron_audiostream_load((struct Iron_AudioStream){0}, 44100, 32, 2);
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
    iron_string_release(&music_path);
    pthread_barrier_destroy(&barrier);
    Iron_audio_close();
    return 0;
}
