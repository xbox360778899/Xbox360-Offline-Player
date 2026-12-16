# XMusic 360

XMusic 360 is an offline music player for a modded Xbox 360. It is designed for local audio files on the console hard disk or a USB device and is built as a homebrew `.xex` with the official [xenosworks/xsdk](https://github.com/xenosworks/xsdk) toolchain.

The project is intentionally independent and does not use Spotify's name, logo, artwork, or service. The current first milestone validates the official XSDK display, text, controller, filesystem, and XEX packaging path.

## Current milestone

The current UI is a dark, green-accented XMusic 360 browser. It scans the supported HDD and USB paths for `.mp3` and `.wav` files. D-pad navigation selects folders and tracks, A starts or pauses the selected track, and Back exits the title cleanly.

The dashboard layout now follows the attached TV music-player reference: an original XMusic 360 black sidebar, local-library cards, a focused track list, and a persistent bottom player bar. It uses only XSDK rectangle/text rendering and original colors; it does not bundle Spotify names, logos, sounds, or artwork.

MP3 playback uses the pinned minimp3 decoder. WAV playback now uses the pinned public-domain/MIT-0 `dr_wav` single-header decoder. Both paths convert signed PCM to the verified XSDK 48 kHz, six-channel audio queue with a one-frame-ahead limit. WAV files with one or two channels are supported; unsupported or malformed files stop cleanly and are logged. Console playback verification is still pending.

## Build

Builds run in GitHub Actions using the official XSDK repository. The workflow produces `xmusic360.xex` as an artifact. No local PC build is required for the phone-only workflow.

The console should have a `hdd:/Music` directory or a supported USB music directory. The first real-console smoke test should verify boot, text rendering, controller navigation, folder scanning, and clean exit before audio decoding is introduced.

## Roadmap

1. Verify the initial XEX on real hardware and record console logs.
2. Add and console-test additional decoders one at a time: FLAC, then OGG.
3. Add local cover art, then MP3 metadata and the XMusic 360 player theme.
4. Add JPEG/PNG decoding and optional online artwork lookup only after offline artwork works.
5. Add AAC/M4A only after selecting a suitable decoder; GPL-licensed code requires approval first.

## License

The project code is released for this repository's development under the MIT license. Third-party components retain their own licenses.
