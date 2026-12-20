# WinMM offline output

Run `python3 -B tests/win64/multimedia/verify.py --reference-only` for the
independent sample vectors and checksums. The full verifier accepts the
runner, AMD64 fixture and scratch directory. It checks import ownership
before running each case under both the interpreter and JIT, each in a
fresh prefix. The PE requires a private entry argument.

## Device contract

The runtime exposes one offline output and no capture devices. Device 0
and `WAVE_MAPPER` select the same sink. The guest can query a format without
opening a stream or receiving a callback. Accepted rates are 8–192 kHz,
mono or stereo, with unsigned PCM8, signed PCM16 or IEEE float32 samples.
The extensible form accepts a 22-byte extension, full-width valid bits and
default or conventional mono/stereo channel masks.

Each submitted header must belong to its stream and keep its prepared
data address. Writes may shorten the original buffer by whole frames.
A write snapshots the audio and drains on the caller unless paused or
already delivering a completion. Restart drains the FIFO. Reset returns
pending blocks with `WHDR_DONE`, drops their audio and zeros that stream's
position. Refilled buffers wait for the current `WOM_DONE` callback to
return. The runtime allows 128 streams, 4,096 registered headers and
4,194,304 queued stereo frames in total. Loops and window, thread and
event callbacks are unsupported.

`audio_frames` counts completed frames across streams and resets in one
runtime. `audio_checksum` is zero until the first frame, then holds 64-bit
FNV-1a over the completed stereo PCM16 bytes in left/right little-endian
order. Mono is duplicated. PCM8 is centered at 128 and scaled by 256.
Float samples are scaled by 32,768, truncated toward zero and saturated
to the signed 16-bit range. NaN becomes zero. The sink uses the source
sample rate for position calculations and performs no resampling.

Timer periods are balanced per runtime. The guest clock already exposes
millisecond units. No audio devices, microphone or host timer settings
are accessed.

## Public API references

The guest wire declarations and expected lifecycle follow Microsoft's
[format](https://learn.microsoft.com/en-us/windows/win32/api/mmreg/ns-mmreg-waveformatex),
[extended format](https://learn.microsoft.com/en-us/windows/win32/api/mmreg/ns-mmreg-waveformatextensible),
[open](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutopen),
[preparation](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutprepareheader),
[completion](https://learn.microsoft.com/en-us/windows/win32/multimedia/wom-done)
and [reset](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutreset)
documentation. The offline scheduling, resource limits, error wording and
outcomes for malformed inputs are explicit choices of this virtual device.
