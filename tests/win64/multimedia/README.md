# Sound, video and input

Run `python3 -B tests/win64/multimedia/verify.py --reference-only` for the
independent sample vectors and checksums. The full verifier accepts the
runner, AMD64 fixture and scratch directory. It checks import ownership
before running each case under both the interpreter and JIT, each in a
fresh prefix. The PE requires a private entry argument.

`files.py` runs `files.c`, which writes WAV files through mmio, compresses
sound with the ACM and pictures with Video for Windows, plays the results
through MCI and PlaySound, and reads them back. The script then parses and
decodes the files with readers written for it alone.

`mpeg.py` codes a small MPEG-1 film with pictures of all three kinds, open
groups and layer I sound, as a system stream and as plain video. `mpeg.c`
opens it with MCI, seeks to every picture forwards, backwards and at
random, paints it on a bitmap and plays the film. The script compares the
pictures with the values it coded.

`mp3.py` makes MP3 frames with one line of the spectrum. `mp3.c` decodes
them with the decoder that is a DirectX media object, in pieces that do not
end where frames do, at the full and at half the rate, and plays them with
MCI. The script checks the number of samples, their pitch and strength.

`input.py` runs `input.c` with an event script. The guest reads the
scripted keys and its own `mouse_event` calls through DirectInput 8:
immediate and buffered data, notification, exclusive access and device
enumeration. No host input is read or sent.

`devices.py` runs `devices.c`, which takes devices away from the message
queue: raw input next to messages and without them, the buffered reader, and
DirectInput in exclusive mode. Its game controllers come from a file that
the guest itself writes (`--controllers FILE`); it reads them through
XInput, DirectInput 5 and 8 and winmm, and unplugs one. The script checks
the speeds of the motors.

`foundation.py` runs `foundation.c`, which opens a WAV file and an MP4 file
made with `afconvert` through the Media Foundation source resolver. It
takes the samples in callbacks on a work queue and writes them out. The
script compares them with the PCM data and with the AAC access units that
its own MP4 reader finds.

`codecs.py` runs `codecs.c`: Media Foundation's encoders, decoders and
converters on a tone and a short film. `record.py` runs `record.c`, which
writes MP4 and WAV files with a sink writer and reads them back with a
source reader. Both scripts judge the samples by comparing them with what
went in. `play.py` runs `play.c`, which plays a film with sound through a
topology and the media session, and through the MFPlay player with a window,
a pause and a seek. Every picture must reach the program's callback and every
frame of the sound the output, unchanged.

`web.py` is a web server on the loopback interface for `web.c`, which reads
files as byte streams, plays a film, a song from its middle and a song
without a length, and closes a stream while the server says nothing. The
server sends parts of files or not, breaks connections and moves files.

`directshow.py` runs `directshow.c`, which plays the same film through a
DirectShow filter graph in the renderer's own window, from the middle after
a still picture, through a sample grabber, and into a new AVI file with the
capture graph builder. The script compares pictures, sound and the streams
of the new file, which it parses itself, with what the film holds.

`evr.py` runs `evr.c`, a program with its own presenter and mixer for the
enhanced video renderer. The presenter takes the film from a filter graph and
six pictures from a media sink, and writes each with its time to a file. The
mixer stands in front of the one of the system and works for its presenter.

`amstream.py` runs `amstream.c`, which reads an AVI and an MPEG-1 film through multimedia
streaming. Once each picture goes into a DirectDraw surface when it is due and
the sound plays by itself. Then pictures and sound are both fetched into
memory, whichever is ready first. The script compares both with the films.

`dsound.py` runs `dsound.c`, which plays known samples through DirectSound
with other rates, volumes, positions in space and an effect. The script
computes every frame that must reach the output and compares checksums.
`xaudio2.py` and `xaudio2.c` do the same for XAudio2 2.7 and 2.9, with a
graph of voices, loops, an effect the program implements and X3DAudio.
`wasapi.py` and `wasapi.c` do it for the Windows audio session API: a stream
fed on its event, volumes of the stream and the session with their
listeners, the conversions of shared mode, and a loopback stream that must
record exactly what the device played.

## Device contract

The runtime exposes one offline output and one MIDI output that ends in it,
and no capture, MIDI input or mixer devices. Device 0 and `WAVE_MAPPER` select the same sink. It takes PCM of
8 to 32 bits and IEEE float, mono or stereo; `WAVE_MAPPER` also takes what
the ACM can decode to PCM.

Each stream plays on its own thread. With `--audio paced`, the default,
buffers last as long as they would be heard, positions follow the clock
and completions arrive with the granularity of a 10 ms device period. With
`--audio instant`, buffers complete at once, which makes tests exact.

`audio_frames` counts completed frames across streams and resets in one
runtime. `audio_checksum` is zero until the first frame, then holds 64-bit
FNV-1a over the completed stereo PCM16 bytes in left/right little-endian
order. Mono is duplicated. PCM8 is centered at 128 and scaled by 256.
Float samples are scaled by 32,768, truncated toward zero and saturated
to the signed 16-bit range. NaN becomes zero. The sink uses the source
sample rate for position calculations and performs no resampling. The volume
applies to the samples.

DirectSound mixes the buffers that play into one such stream, 44,100 frames
a second unless the program sets another format for the primary buffer. A
buffer at another rate is drawn with straight lines between its samples.
There is no stream while nothing plays. XAudio2 runs its graph every 10 ms.
What the mastering voice makes is one stream too, without the passes in
which no source had anything to play and all was silent.

WASAPI has one render endpoint, the same output, in shared mode only, with
a mix format of stereo floats at 44,100 Hz and periods of 10 ms. A period
in which streams had less than that to play is as long as the longest of
them, so the count is what the program wrote. The endpoint volume belongs
to the amplifier: it is kept and reported, but the samples do not change.

DirectShow's sound renderer plays through a DirectSound buffer, so what is
said there holds for it. Its clock is the position of that buffer, which
video renderers follow.

Timer periods are balanced per runtime. No audio devices, microphone or host timer settings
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
