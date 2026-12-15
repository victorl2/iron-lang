> **Audio reference**
>
> Every `raudio.c` binding — audio device, Wave (CPU), Sound (short GPU one-shot), Music (streaming BGM), AudioStream (low-level).

## Audio device {#device}

### `Audio.init() / Audio.close() / Audio.is_ready() -> Bool` {#audio-init}

Category: [Device](#device) · raylib: `InitAudioDevice / CloseAudioDevice / IsAudioDeviceReady`

Open/close the audio device. Required before any Sound/Music/Wave call.

```iron
Audio.init()
-- ... audio calls ...
Audio.close()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2517) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Audio.set_master_volume(volume: Float32) / get_master_volume() -> Float32` {#audio-master-volume}

Category: [Device](#device) · raylib: `SetMasterVolume / GetMasterVolume`

Global output volume in \[0, 1].

```iron
Audio.set_master_volume(Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2520) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Wave {#wave}

### `Wave.load(filePath: String) -> Wave` {#wave-load}

Category: [Wave](#wave) · raylib: `LoadWave`

Load WAV/OGG/MP3/FLAC/QOA/XM/MOD from disk.

```iron
val w = Wave.load("tests/assets/bounce.wav")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2543) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.load_from_memory(fileType: String, data: [UInt8], dataSize: Int32) -> Wave` {#wave-load-from-memory}

Category: [Wave](#wave) · raylib: `LoadWaveFromMemory`

Load Wave from in-memory byte buffer (first live `[UInt8]` FFI consumer).

```iron
val w = Wave.load_from_memory(".wav", bytes, Int32(bytes.length))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2544) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.is_valid(wave) -> Bool / Wave.unload(wave)` {#wave-is-valid}

Category: [Wave](#wave) · raylib: `IsWaveValid / UnloadWave`

Validity guard + release sample buffer.

```iron
if Wave.is_valid(w) { Wave.unload(w) }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2547) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.copy(wave) -> Wave / crop(wave, initFrame, finalFrame) / format(wave, sampleRate, sampleSize, channels)` {#wave-copy}

Category: [Wave](#wave) · raylib: `WaveCopy / Crop / Format`

Deep copy; frame-range crop; sample-rate / bit-depth / channel conversion.

```iron
val short = Wave.crop(w, Int32(0), Int32(22050))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2570) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.load_samples(wave) -> [Float32]` {#wave-samples}

Category: [Wave](#wave) · raylib: `LoadWaveSamples`

Read PCM samples into a Float32 array for inspection/DSP.

```iron
val samples = Wave.load_samples(w)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2573) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.export(wave, filePath) -> Bool / Wave.export_as_code(wave, filePath) -> Bool` {#wave-export}

Category: [Wave](#wave) · raylib: `ExportWave / ExportWaveAsCode`

Write Wave to disk as WAV; emit as C source.

```iron
Wave.export(w, "bounce.wav")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2549) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.to_sound(wave) -> Sound` {#wave-to-sound}

Category: [Wave](#wave) · raylib: `LoadSoundFromWave`

Upload Wave → GPU Sound for playback. The Wave itself is still owned by you.

```iron
val s = Wave.to_sound(w)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2581) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Sound {#sound}

### `Sound.load(filePath: String) -> Sound` {#sound-load}

Category: [Sound](#sound) · raylib: `LoadSound`

Load sound file directly (internally = `LoadWave` + `LoadSoundFromWave`).

```iron
val bounce = Sound.load("tests/assets/bounce.wav")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2598) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.from_wave(wave) / alias(source) / unload_alias(alias)` {#sound-alias}

Category: [Sound](#sound) · raylib: `LoadSoundFromWave / LoadSoundAlias / UnloadSoundAlias`

Aliases share sample buffer — cheap way to play overlapping copies of the same one-shot.

```iron
val copy = Sound.alias(bounce)
Sound.play(copy)
Sound.unload_alias(copy)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2599) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Sound.is_valid(sound) / unload(sound)` {#sound-is-valid}

Category: [Sound](#sound) · raylib: `IsSoundValid / UnloadSound`

Guard + release.

```iron
if Sound.is_valid(bounce) { Sound.unload(bounce) }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2602) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.play / stop / pause / resume(sound) / is_playing(sound) -> Bool` {#sound-play}

Category: [Sound](#sound) · raylib: `PlaySound / StopSound / PauseSound / ResumeSound / IsSoundPlaying`

Playback controls for one-shots.

```iron
if Rectangle.collides(paddle, ball) {
    Sound.play(bounce)
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2617) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.set_volume / set_pitch / set_pan(sound, value: Float32)` {#sound-set-params}

Category: [Sound](#sound) · raylib: `SetSoundVolume / Pitch / Pan`

Per-sound volume \[0..1], pitch multiplier (1.0 = normal), pan \[0..1] (0.5 = center).

```iron
Sound.set_volume(bounce, Float32(0.8))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2626) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Sound.update(sound, data: [Float32], sampleCount: Int32)` {#sound-update}

Category: [Sound](#sound) · raylib: `UpdateSound`

Overwrite the sample buffer with new data. Useful for generated sounds.

The buffer holds frames of two `Float32` (left, right), whatever the format of the wave the sound came from. The count is in frames and is held to what the list has (its length / 2) and to the sound's `frameCount`.

```iron
Sound.update(s, samples, Int32(samples.length))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2638) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Music {#music}

### `Music.load(filePath: String) -> Music / Music.load_from_memory(fileType, data: [UInt8], dataSize)` {#music-load}

Category: [Music](#music) · raylib: `LoadMusicStream / LoadMusicStreamFromMemory`

Streaming long audio from file or memory.

```iron
val bgm = Music.load("tests/assets/loop.ogg")
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2653) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.is_valid(music) / unload(music)` {#music-is-valid}

Category: [Music](#music) · raylib: `IsMusicValid / UnloadMusicStream`

Guard + release.

```iron
if Music.is_valid(bgm) { Music.unload(bgm) }
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2656) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.play / is_playing / update / stop / pause / resume(music)` {#music-play}

Category: [Music](#music) · raylib: `PlayMusicStream / IsMusicStreamPlaying / UpdateMusicStream / StopMusicStream / PauseMusicStream / ResumeMusicStream`

**Call `Music.update(m)` every frame** to feed the decoder's circular buffer.

```iron
Music.play(bgm)
while not Window.should_close() {
    Music.update(bgm)
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2700) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.seek(music, position: Float32) / get_time_length(music) / get_time_played(music) -> Float32` {#music-seek}

Category: [Music](#music) · raylib: `SeekMusicStream / GetMusicTimeLength / GetMusicTimePlayed`

Seconds-based transport controls.

```iron
val t = Music.get_time_played(bgm)
Music.seek(bgm, Float32(30.0))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2713) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.set_volume / set_pitch / set_pan / set_looping(music, value)` {#music-set-params}

Category: [Music](#music) · raylib: `SetMusicVolume / Pitch / Pan + SetMusicStreamLooping`

Per-track mixer parameters plus loop flag. `set_looping` returns the updated `Music` value.

```iron
var bgm2 = Music.set_looping(bgm, true)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2714) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## AudioStream {#audiostream}

### `AudioStream.load(sampleRate: UInt32, sampleSize: UInt32, channels: UInt32) -> AudioStream` {#audiostream-load}

Category: [AudioStream](#audiostream) · raylib: `LoadAudioStream`

Low-level PCM stream you feed manually. Used internally by Music and exposed for synthesis.

```iron
val st = AudioStream.load(UInt32(44100), UInt32(16), UInt32(2))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2735) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.update(stream, data: [Float32], frameCount: Int32) / is_processed(stream) -> Bool` {#audiostream-update}

Category: [AudioStream](#audiostream) · raylib: `UpdateAudioStream / IsAudioStreamProcessed`

Supply new PCM data when `is_processed` says the next buffer is free.

```iron
if AudioStream.is_processed(st) {
    AudioStream.update(st, samples, Int32(samples.length))
}
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2739) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.is_valid(stream) / unload(stream)` {#audiostream-is-valid}

Category: [AudioStream](#audiostream) · raylib: `IsAudioStreamValid / UnloadAudioStream`

Guard + release.

```iron
AudioStream.unload(st)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2737) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.play / pause / resume / stop / is_playing(stream)` {#audiostream-play}

Category: [AudioStream](#audiostream) · raylib: `PlayAudioStream / PauseAudioStream / ResumeAudioStream / StopAudioStream / IsAudioStreamPlaying`

Playback transport.

```iron
AudioStream.play(st)
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2741) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.set_volume / set_pitch / set_pan(stream, value: Float32)` {#audiostream-params}

Category: [AudioStream](#audiostream) · raylib: `SetAudioStream*`

Per-stream mixer params.

```iron
AudioStream.set_volume(st, Float32(0.7))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2746) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.set_buffer_size_default(size: Int32)` {#audiostream-buffer-size}

Category: [AudioStream](#audiostream) · raylib: `SetAudioStreamBufferSizeDefault`

Tweak the default frame-size for newly-loaded streams (affects latency / CPU).

```iron
AudioStream.set_buffer_size_default(Int32(4096))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2753) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Audio callbacks {#callbacks}

> **Declared, but not yet usable**
>
> The following callback-based audio APIs are declared in `raylib.iron`, but they are not usable from Iron yet. The missing piece is compiler support for passing Iron closures through this FFI callback shape. Until that lands, use `AudioStream.update` in the main loop instead.

### `AudioStream.set_callback(stream, cb: threadsafe func(Int, UInt32) -> Void)` *(currently unavailable)* {#audiostream-set-callback}

Category: [Callbacks](#callbacks) · raylib: `SetAudioStreamCallback`

Per-stream audio-thread callback. This API is documented for completeness, but it is not usable from Iron yet; use the `update` pattern instead.

```iron
-- Not yet available from Iron.
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2753) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.attach_processor(stream, cb) / detach_processor(stream)` *(currently unavailable)* {#audiostream-attach-processor}

Category: [Callbacks](#callbacks) · raylib: `AttachAudioStreamProcessor / Detach`

Add or remove a per-stream DSP processor. This API is not usable from Iron yet for the same callback-FFI reason.

```iron
-- Not yet available from Iron.
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2753) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Audio.attach_mixed_processor(cb) / detach_mixed_processor()` *(currently unavailable)* {#audio-attach-mixed}

Category: [Callbacks](#callbacks) · raylib: `AttachAudioMixedProcessor / DetachAudioMixedProcessor`

Master-bus DSP processor applied to every stream. This API is not usable from Iron yet.

```iron
-- Not yet available from Iron.
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/main/src/stdlib/raylib.iron#L2753) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## See also {#see-also}

- [Wave](/raylib/reference/types.html#wave), [Sound](/raylib/reference/types.html#sound), [Music](/raylib/reference/types.html#music), [AudioStream](/raylib/reference/types.html#audiostream) types.
- [Files reference](/raylib/reference/file.html) — loading byte buffers for `*.load_from_memory` APIs.
- [Guide → Pong audio](/raylib/#audio) for a working bounce-sound example.
