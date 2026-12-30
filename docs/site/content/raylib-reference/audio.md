<!-- doctest-imports: raylib io -->
<!-- doctest-build-only: the examples open a window, play sound or load files that are not there -->
> **Audio reference**
>
> Every `raudio.c` binding — audio device, Wave (CPU), Sound (short GPU one-shot), Music (streaming BGM), AudioStream (low-level).

## Audio device {#device}

### `Audio.init() / Audio.close() / Audio.is_ready() -> Bool` {#audio-init}

Category: [Device](#device) · raylib: `InitAudioDevice / CloseAudioDevice / IsAudioDeviceReady`

Open/close the audio device. Required before any Sound/Music/Wave call.<!-- unreleased --> `init` returns `Result[Void, RaylibError]`: `AudioDeviceInit(step, number)` when there is no device to open.<!-- /unreleased -->

<!-- unreleased -->
```iron
Audio.init().expect("Audio.init")
-- ... audio calls ...
Audio.close()
```
<!-- /unreleased -->
<!-- released:
```released iron
Audio.init()
-- ... audio calls ...
Audio.close()
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2907) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Audio.set_master_volume(volume: Float32) / get_master_volume() -> Float32` {#audio-master-volume}

Category: [Device](#device) · raylib: `SetMasterVolume / GetMasterVolume`

Global output volume in \[0, 1].

```iron
Audio.set_master_volume(Float32(0.5))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2910) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Audio.detach_all() / active_slot_count() -> Int32` {#audio-detach-all}

Category: [Device](#device) · Iron's play registry (no raylib counterpart)

Sounds and music that are playing hold one of 16 play slots. `active_slot_count` is how many are held; `detach_all` stops everything that is playing and frees every slot.<!-- unreleased --> A sound that ended by itself gives its slot to the next play that finds no free one, and is counted until then.<!-- /unreleased -->

```iron
Audio.detach_all()
val playing = Audio.active_slot_count()
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2912) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_slot_bookkeeping.iron)

## Wave {#wave}

### `Wave.load(filePath: String) -> Wave` {#wave-load}

Category: [Wave](#wave) · raylib: `LoadWave`

Load WAV/OGG/MP3/FLAC/QOA/XM/MOD from disk.<!-- unreleased --> Returns `Result[Wave, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val w = Wave.load("tests/assets/bounce.wav").expect("Wave.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("tests/assets/bounce.wav")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2939) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.load_from_memory(fileType: String, data: [UInt8], dataSize: Int32) -> Wave` {#wave-load-from-memory}

Category: [Wave](#wave) · raylib: `LoadWaveFromMemory`

Load Wave from in-memory byte buffer (first live `[UInt8]` FFI consumer).<!-- unreleased --> Returns `Result[Wave, RaylibError]`, and takes no `dataSize`: the list knows its length.<!-- /unreleased -->

<!-- unreleased -->
```iron
var data = IO.read_file("assets/data.bin").expect("IO.read_file")
val bytes = data.bytes().to_list()
val w = Wave.load_from_memory(".wav", bytes).expect("Wave.load_from_memory")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bytes = Files.load_data("assets/data.bin")
val w = Wave.load_from_memory(".wav", bytes, Int32(bytes.len()))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2940) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.is_valid(wave) -> Bool / Wave.unload(wave)` {#wave-is-valid}

Category: [Wave](#wave) · raylib: `IsWaveValid / UnloadWave`

Validity guard + release sample buffer.

<!-- unreleased -->
```iron
val w = Wave.load("assets/bounce.wav").expect("Wave.load")
if Wave.is_valid(w) { Wave.unload(w) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("assets/bounce.wav")
if Wave.is_valid(w) { Wave.unload(w) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2941) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.copy(wave) -> Wave / crop(wave, initFrame, finalFrame) / format(wave, sampleRate, sampleSize, channels)` {#wave-copy}

Category: [Wave](#wave) · raylib: `WaveCopy / Crop / Format`

Deep copy; frame-range crop; sample-rate / bit-depth / channel conversion.<!-- unreleased --> `crop` stops the program for a range that is empty or leaves the wave.<!-- /unreleased -->

<!-- unreleased -->
```iron
val w = Wave.load("assets/bounce.wav").expect("Wave.load")
val short = Wave.crop(w, Int32(0), Int32(22050))
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("assets/bounce.wav")
val short = Wave.crop(w, Int32(0), Int32(22050))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2964) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.load_samples(wave) -> [Float32]` {#wave-samples}

Category: [Wave](#wave) · raylib: `LoadWaveSamples`

Read PCM samples into a Float32 array for inspection/DSP.

<!-- unreleased -->
```iron
val w = Wave.load("assets/bounce.wav").expect("Wave.load")
val samples = Wave.load_samples(w)
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("assets/bounce.wav")
val samples = Wave.load_samples(w)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2969) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.export(wave, filePath) -> Bool / Wave.export_as_code(wave, filePath) -> Bool` {#wave-export}

Category: [Wave](#wave) · raylib: `ExportWave / ExportWaveAsCode`

Write Wave to disk as WAV; emit as C source.<!-- unreleased --> Both return `Result[Void, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val w = Wave.load("assets/bounce.wav").expect("Wave.load")
Wave.export(w, "bounce.wav").expect("Wave.export")
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("assets/bounce.wav")
Wave.export(w, "bounce.wav")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2944) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Wave.to_sound(wave) -> Sound` {#wave-to-sound}

Category: [Wave](#wave) · raylib: `LoadSoundFromWave`

Upload Wave → GPU Sound for playback. The Wave itself is still owned by you.<!-- unreleased --> Returns `Result[Sound, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val w = Wave.load("assets/bounce.wav").expect("Wave.load")
val s = Wave.to_sound(w).expect("Wave.to_sound")
```
<!-- /unreleased -->
<!-- released:
```released iron
val w = Wave.load("assets/bounce.wav")
val s = Wave.to_sound(w)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2976) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Sound {#sound}

### `Sound.load(filePath: String) -> Sound` {#sound-load}

Category: [Sound](#sound) · raylib: `LoadSound`

Load sound file directly (internally = `LoadWave` + `LoadSoundFromWave`).<!-- unreleased --> Returns `Result[Sound, RaylibError]`; the error is `AudioDeviceNotReady` before `Audio.init`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val bounce = Sound.load("tests/assets/bounce.wav").expect("Sound.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bounce = Sound.load("tests/assets/bounce.wav")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2995) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.from_wave(wave) / alias(source) / unload_alias(alias)` {#sound-alias}

Category: [Sound](#sound) · raylib: `LoadSoundFromWave / LoadSoundAlias / UnloadSoundAlias`

Aliases share sample buffer — cheap way to play overlapping copies of the same one-shot.<!-- unreleased --> `from_wave` and `alias` return `Result[Sound, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val bounce = Sound.load("assets/bounce.wav").expect("Sound.load")
val echo = Sound.alias(bounce).expect("Sound.alias")
Sound.play(echo)
Sound.unload_alias(echo)
```
<!-- /unreleased -->
<!-- released:
```released iron
val bounce = Sound.load("assets/bounce.wav")
val echo = Sound.alias(bounce)
val _ = Sound.play(echo)
Sound.unload_alias(echo)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2996) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Sound.is_valid(sound) / unload(sound)` {#sound-is-valid}

Category: [Sound](#sound) · raylib: `IsSoundValid / UnloadSound`

Guard + release.

<!-- unreleased -->
```iron
val bounce = Sound.load("assets/bounce.wav").expect("Sound.load")
if Sound.is_valid(bounce) { Sound.unload(bounce) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val bounce = Sound.load("assets/bounce.wav")
if Sound.is_valid(bounce) { Sound.unload(bounce) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2998) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.play / stop / pause / resume(sound) / is_playing(sound) -> Bool` {#sound-play}

Category: [Sound](#sound) · raylib: `PlaySound / StopSound / PauseSound / ResumeSound / IsSoundPlaying`

Playback controls for one-shots.<!-- released:  `play` returns `Result[Void, AudioError]`: `Err(AudioError.DeviceNotReady)` when the audio device is not open, `Err(AudioError.NoFreeSlot)` when all 16 play slots are in use.--><!-- unreleased --> `play` returns `Result[Void, RaylibError]`: `AudioDeviceNotReady` when the audio device is not open, `NoFreeSlot` when all 16 play slots are in use, `Empty` for a sound that holds nothing.<!-- /unreleased -->

<!-- unreleased -->
```iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
val ball = Rectangle(Float32(5.0), Float32(295.0), Float32(10.0), Float32(10.0))
val bounce = Sound.load("assets/bounce.wav").expect("Sound.load")
if Rectangle.collides(paddle, ball) {
    Sound.play(bounce)
}
```
<!-- /unreleased -->
<!-- released:
```released iron
val paddle = Rectangle(Float32(0.0), Float32(250.0), Float32(10.0), Float32(100.0))
val ball = Rectangle(Float32(5.0), Float32(295.0), Float32(10.0), Float32(10.0))
val bounce = Sound.load("assets/bounce.wav")
if Rectangle.collides(paddle, ball) {
    val _ = Sound.play(bounce)
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3014) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/examples/pong/pong.iron)

### `Sound.set_volume / set_pitch / set_pan(sound, value: Float32)` {#sound-set-params}

Category: [Sound](#sound) · raylib: `SetSoundVolume / Pitch / Pan`

Per-sound volume \[0..1], pitch multiplier (1.0 = normal), pan \[0..1] (0.5 = center).

<!-- unreleased -->
```iron
val bounce = Sound.load("assets/bounce.wav").expect("Sound.load")
Sound.set_volume(bounce, Float32(0.8))
```
<!-- /unreleased -->
<!-- released:
```released iron
val bounce = Sound.load("assets/bounce.wav")
Sound.set_volume(bounce, Float32(0.8))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3022) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Sound.update(sound, data: [Float32], sampleCount: Int32)` {#sound-update}

Category: [Sound](#sound) · raylib: `UpdateSound`

Overwrite the sample buffer with new data. Useful for generated sounds.

The buffer holds frames of two `Float32` (left, right), whatever the format of the wave the sound came from. The count is in frames and is held to what the list has (its length / 2) and to the sound's `frameCount`.

<!-- unreleased -->
```iron
val s = Sound.load("assets/bounce.wav").expect("Sound.load")
val samples: [Float32] = [Float32(0.0), Float32(0.5), Float32(0.0), Float32(-0.5)]
Sound.update(s, samples, Int32(samples.len()))
```
<!-- /unreleased -->
<!-- released:
```released iron
val s = Sound.load("assets/bounce.wav")
val samples: [Float32] = [Float32(0.0), Float32(0.5), Float32(0.0), Float32(-0.5)]
Sound.update(s, samples, Int32(samples.len()))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3034) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Music {#music}

### `Music.load(filePath: String) -> Music / Music.load_from_memory(fileType, data: [UInt8], dataSize)` {#music-load}

Category: [Music](#music) · raylib: `LoadMusicStream / LoadMusicStreamFromMemory`

Streaming long audio from file or memory.<!-- unreleased --> Both return `Result[Music, RaylibError]`, and `load_from_memory` takes no `dataSize`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val bgm = Music.load("tests/assets/loop.ogg").expect("Music.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("tests/assets/loop.ogg")
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3051) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.is_valid(music) / unload(music)` {#music-is-valid}

Category: [Music](#music) · raylib: `IsMusicValid / UnloadMusicStream`

Guard + release.

<!-- unreleased -->
```iron
val bgm = Music.load("assets/theme.ogg").expect("Music.load")
if Music.is_valid(bgm) { Music.unload(bgm) }
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("assets/theme.ogg")
if Music.is_valid(bgm) { Music.unload(bgm) }
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3053) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.play / is_playing / update / stop / pause / resume(music)` {#music-play}

Category: [Music](#music) · raylib: `PlayMusicStream / IsMusicStreamPlaying / UpdateMusicStream / StopMusicStream / PauseMusicStream / ResumeMusicStream`

**Call `Music.update(m)` every frame** to feed the decoder's circular buffer. `play` returns<!-- released:  `Result[Void, AudioError]`,--><!-- unreleased --> `Result[Void, RaylibError]`,<!-- /unreleased --> as `Sound.play` does.

<!-- unreleased -->
```iron
val bgm = Music.load("assets/theme.ogg").expect("Music.load")
Music.play(bgm)
while not Window.should_close() {
    Music.update(bgm)
}
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("assets/theme.ogg")
val _ = Music.play(bgm)
while not Window.should_close() {
    Music.update(bgm)
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3097) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.seek(music, position: Float32) / get_time_length(music) / get_time_played(music) -> Float32` {#music-seek}

Category: [Music](#music) · raylib: `SeekMusicStream / GetMusicTimeLength / GetMusicTimePlayed`

Seconds-based transport controls.

<!-- unreleased -->
```iron
val bgm = Music.load("assets/theme.ogg").expect("Music.load")
val t = Music.get_time_played(bgm)
Music.seek(bgm, Float32(30.0))
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("assets/theme.ogg")
val t = Music.get_time_played(bgm)
Music.seek(bgm, Float32(30.0))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3109) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Music.set_volume / set_pitch / set_pan / set_looping(music, value)` {#music-set-params}

Category: [Music](#music) · raylib: `SetMusicVolume / Pitch / Pan + SetMusicStreamLooping`

Per-track mixer parameters plus loop flag. `set_looping` returns the updated `Music` value.

<!-- unreleased -->
```iron
val bgm = Music.load("assets/theme.ogg").expect("Music.load")
var bgm2 = Music.set_looping(bgm, true)
```
<!-- /unreleased -->
<!-- released:
```released iron
val bgm = Music.load("assets/theme.ogg")
var bgm2 = Music.set_looping(bgm, true)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3110) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## AudioStream {#audiostream}

### `AudioStream.load(sampleRate: UInt32, sampleSize: UInt32, channels: UInt32) -> AudioStream` {#audiostream-load}

Category: [AudioStream](#audiostream) · raylib: `LoadAudioStream`

Low-level PCM stream you feed manually. Used internally by Music and exposed for synthesis.<!-- unreleased --> Returns `Result[AudioStream, RaylibError]`.<!-- /unreleased -->

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(16), UInt32(2)).expect("AudioStream.load")
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(16), UInt32(2))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3133) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.update(stream, data: [Float32], frameCount: Int32) / is_processed(stream) -> Bool` {#audiostream-update}

Category: [AudioStream](#audiostream) · raylib: `UpdateAudioStream / IsAudioStreamProcessed`

Supply new PCM data when `is_processed` says the next buffer is free.

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1)).expect("AudioStream.load")
val samples: [Float32] = [Float32(0.0), Float32(0.5), Float32(0.0), Float32(-0.5)]
if AudioStream.is_processed(st) {
    AudioStream.update(st, samples, Int32(samples.len()))
}
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1))
val samples: [Float32] = [Float32(0.0), Float32(0.5), Float32(0.0), Float32(-0.5)]
if AudioStream.is_processed(st) {
    AudioStream.update(st, samples, Int32(samples.len()))
}
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3137) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.is_valid(stream) / unload(stream)` {#audiostream-is-valid}

Category: [AudioStream](#audiostream) · raylib: `IsAudioStreamValid / UnloadAudioStream`

Guard + release.

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1)).expect("AudioStream.load")
AudioStream.unload(st)
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1))
AudioStream.unload(st)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3134) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.play / pause / resume / stop / is_playing(stream)` {#audiostream-play}

Category: [AudioStream](#audiostream) · raylib: `PlayAudioStream / PauseAudioStream / ResumeAudioStream / StopAudioStream / IsAudioStreamPlaying`

Playback transport.

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1)).expect("AudioStream.load")
AudioStream.play(st)
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1))
AudioStream.play(st)
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3139) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.set_volume / set_pitch / set_pan(stream, value: Float32)` {#audiostream-params}

Category: [AudioStream](#audiostream) · raylib: `SetAudioStream*`

Per-stream mixer params.

<!-- unreleased -->
```iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1)).expect("AudioStream.load")
AudioStream.set_volume(st, Float32(0.7))
```
<!-- /unreleased -->
<!-- released:
```released iron
val st = AudioStream.load(UInt32(44100), UInt32(32), UInt32(1))
AudioStream.set_volume(st, Float32(0.7))
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3144) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.set_buffer_size_default(size: Int32)` {#audiostream-buffer-size}

Category: [AudioStream](#audiostream) · raylib: `SetAudioStreamBufferSizeDefault`

Tweak the default frame-size for newly-loaded streams (affects latency / CPU).

```iron
AudioStream.set_buffer_size_default(Int32(4096))
```

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3148) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## Audio callbacks {#callbacks}

<!-- unreleased -->
raylib calls a function of the program for each piece of sound it needs or has made. The function gets the address of the samples, as an `Int`, and the number of frames there. A frame holds one sample for each channel, and the samples of a frame lie next to each other.

- **It runs on the audio thread**, while the program goes on, so its type is `threadsafe func(Int, UInt32) -> Void`: it may capture atomics, channels and locks, not a `var` of the function around it. Keep it short, and do not wait, print or load in it: a late callback is heard as a gap. Call no method of `Audio`, `Sound`, `Music` or `AudioStream` in it: the mixer holds its lock while the function runs, and the call would wait for ever.
- **What it captured lives as long as raylib can call it**: until the callback is detached or replaced, or its stream is unloaded.
- **To read or write the samples**, give the address and the count to a C function (`extern func`). A program that makes its samples in Iron uses [`AudioStream.update`](#audiostream-update) in its main loop instead.
<!-- /unreleased -->
<!-- released:
> **Declared, but not yet usable**
>
> The following callback-based audio APIs are declared in `raylib.iron`, but they are not usable from Iron yet. The missing piece is compiler support for passing Iron closures through this FFI callback shape. Until that lands, use `AudioStream.update` in the main loop instead.
-->

### `AudioStream.set_callback(stream, cb: threadsafe func(Int, UInt32) -> Void)`<!-- released:  *(currently unavailable)*--> {#audiostream-set-callback}

Category: [Callbacks](#callbacks) · raylib: `SetAudioStreamCallback`

<!-- unreleased -->Gives the stream a function that fills its buffer, in place of `update`. The buffer has the format the stream was loaded with: 32-bit floats when `sampleSize` is 32. The function is called while the stream plays. A second `set_callback` replaces the first.<!-- /unreleased --><!-- released: Per-stream audio-thread callback. This API is documented for completeness, but it is not usable from Iron yet; use the `update` pattern instead. -->

<!-- unreleased -->
```iron
import atomic

val asked = AtomicInt.new(0)
val st = AudioStream.load(UInt32(48000), UInt32(32), UInt32(1)).expect("AudioStream.load")
st.set_callback(func(buffer: Int, frames: UInt32) {
    asked.add(Int(frames))
})
st.play()
```
<!-- /unreleased -->
<!-- released:
```released iron
-- Not yet available from Iron.
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3150) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `AudioStream.attach_processor(stream, cb) / detach_processor(stream)`<!-- released:  *(currently unavailable)*--> {#audiostream-attach-processor}

Category: [Callbacks](#callbacks) · raylib: `AttachAudioStreamProcessor / Detach`

<!-- unreleased -->A processor sees the sound of one stream after raylib converted it for the device, 32-bit floats in two channels, and may change it in place. A stream may have several. They run in the order they were attached, and `detach_processor` removes them all. The stream of a music is `music.stream`.<!-- /unreleased --><!-- released: Add or remove a per-stream DSP processor. This API is not usable from Iron yet for the same callback-FFI reason. -->

<!-- unreleased -->
```iron
import atomic

val heard = AtomicInt.new(0)
val bgm = Music.load("assets/theme.ogg").expect("Music.load")
bgm.stream.attach_processor(func(buffer: Int, frames: UInt32) {
    heard.add(Int(frames))
})
Music.play(bgm)
-- ... and when it is not needed any more:
bgm.stream.detach_processor()
```
<!-- /unreleased -->
<!-- released:
```released iron
-- Not yet available from Iron.
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L3152) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

### `Audio.attach_mixed_processor(cb) / detach_mixed_processor()`<!-- released:  *(currently unavailable)*--> {#audio-attach-mixed}

Category: [Callbacks](#callbacks) · raylib: `AttachAudioMixedProcessor / DetachAudioMixedProcessor`

<!-- unreleased -->A processor of the whole mix, called for every piece of sound that goes to the device, also when nothing plays: 32-bit floats in two channels. `detach_mixed_processor` removes every one.<!-- /unreleased --><!-- released: Master-bus DSP processor applied to every stream. This API is not usable from Iron yet. -->

<!-- unreleased -->
```iron
import atomic

val mixed = AtomicInt.new(0)
Audio.attach_mixed_processor(func(buffer: Int, frames: UInt32) {
    mixed.add(Int(frames))
})
-- ... and when it is not needed any more:
Audio.detach_mixed_processor()
```
<!-- /unreleased -->
<!-- released:
```released iron
-- Not yet available from Iron.
```
-->

[raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) · [Iron source](https://github.com/victorl2/iron-lang/blob/v9.0.0-alpha/src/stdlib/raylib.iron#L2915) · [Test usage](https://github.com/victorl2/iron-lang/blob/main/tests/manual/audio_smoke.iron)

## See also {#see-also}

- [Wave](/raylib/reference/types.html#wave), [Sound](/raylib/reference/types.html#sound), [Music](/raylib/reference/types.html#music), [AudioStream](/raylib/reference/types.html#audiostream) types.
- [Files reference](/raylib/reference/file.html) — loading byte buffers for `*.load_from_memory` APIs.
- [Guide → Pong audio](/raylib/#audio) for a working bounce-sound example.
