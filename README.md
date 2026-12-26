<img src="docs/icon.png" width="64" align="left" alt="">

# R Sound Editor

A recorder and small waveform editor for Haiku OS.

[한국어](README.ko.md)

![Recording, with the waveform scrolling live](docs/recording.png)

Haiku OS's stock SoundRecorder renders its scope from a finished `BMediaTrack`, so the waveform only appears once you stop recording — you cannot see whether the microphone is picking anything up while a take is running. Here the trace scrolls live; once stopped, the same view shows the whole take and can be dragged to select a region to edit.

The recording is held in memory as float frames, so every edit (cut, gain, fades, normalize, speed, silence removal) is lossless until the WAV is written, and every edit can be undone.

## Requirements

Haiku OS (x86 or x86_64). Build it on the machine you are going to run it on — no cross-compiler needed.

Also builds and runs on arm64, cross-compiled against the Haiku kits; it needs nothing outside them. Packages are made for x86_64, arm64 and 32-bit x86 (`rsoundeditor_x86`).

## Install

```sh
./install.sh
```

This compiles it, puts the binary in `~/config/non-packaged/apps/`, adds it to **Deskbar → Applications**, and puts a link on the Desktop.

```sh
./install.sh --build-only   # compile in place, install nothing
./install.sh --uninstall    # remove it again
```

## Using it

- Live scrolling waveform while recording
- Mono / stereo, or **Auto** — listens for the first 0.5 s and commits to whichever the input actually is
- Playback with elapsed/total time and a playhead that tracks it
- Drag on the waveform to select a region; delete it, trim to it, or silence it (`Delete` or `Backspace` deletes the selection)
- Volume ±3 dB, normalize to a peak level, fade in and fade out — on the selection, or the whole sound when nothing is selected (see [Volume](#volume))
- Speed ×1.25 / ×0.8 — the document itself is resampled, so the change survives export
- Undo and redo for every edit (`Alt+Z`, `Shift+Alt+Z`); the window title ends in `*` while there are unsaved changes
- Open WAV files — PCM 8/16/24/32-bit and float 32/64-bit, mono or stereo (more channels keep the first two) — from **File → Open WAV...**, by dropping one on the window, or with Tracker's *Open with*
- Save as WAV (16-bit PCM) through a file panel
- English and Korean UI, switchable at runtime from the **Language** menu; starts in the system language

## Volume

Each of these works on the dragged selection, or on the whole sound when nothing is selected, and is one undo step.

| Item | Key | |
|---|---|---|
| Louder (+3 dB) / Quieter (−3 dB) | `Alt++` / `Alt+-` | |
| Normalize... | `Alt+N` | asks for a peak level (default −1.0 dBFS, from −60 to 0) and scales so the loudest sample reaches it. The channels are linked: both get the same gain, so the stereo balance stays as it was. It also brings a hotter-than-full-scale float file down to the level |
| Fade in | `Alt+F` | from silence on the first frame to the unchanged sound on the last |
| Fade out | `Shift+Alt+F` | from the unchanged sound on the first frame to silence on the last |
| Fade shape | | **Linear**, or **Smooth (S-curve)**, a raised cosine that eases in and out at both ends |

No edit ever pushes a sample past full scale. The status line says what was done (for normalize: the peak before, the level, and the gain in dB). Normalize leaves a silent selection alone (nothing above −100 dBFS) and says so.

## Silence

![Four pauses detected and marked in red](docs/silence.png)

**Silence → Detect silence...** finds every stretch that stays below a threshold for at least a minimum length, and marks it on the waveform in red; the status line counts them. The small dialog asks for three values:

| Setting | Default | |
|---|---|---|
| Threshold | −45 dBFS | a frame is silent when no channel's sample reaches it |
| Minimum length | 0.5 s | shorter pauses, such as those inside a sentence, are left alone |
| Shorten to | 0.3 s | the length *Shorten silences* leaves |

Three actions then work on the whole recording, each as a single undo step:

- **Trim leading and trailing silence** — only the silence before the first sound and after the last
- **Remove all silences**
- **Shorten silences to 0.30 s** — keeps half the length on each side of every pause, so the sound around it keeps its own decay and attack

The actions detect again with the current settings, so they never act on stale marks, and they refuse to remove a recording that is silent from end to end. The marks follow every edit; **Clear silence marks** hides them. This is separate from **Edit → Silence selection**, which still mutes a dragged region in place.

## Tests

The sample-level parts — the buffer, undo history, silence detection, fades, normalize and the WAV reader and writer — need no Haiku kits, and their unit tests run on any machine with a C++11 compiler:

```sh
tests/run.sh
```

## License

MIT

## AI disclosure

Parts of R Sound Editor were developed with the assistance of AI coding tools
(Anthropic's Claude). All code has been reviewed and tested by the author.
