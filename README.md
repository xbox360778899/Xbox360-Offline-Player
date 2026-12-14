# XMusic 360

XMusic 360 is an offline music player for a modded Xbox 360. It is designed for local audio files on the console hard disk or a USB device and is built as a homebrew `.xex` with the official [xenosworks/xsdk](https://github.com/xenosworks/xsdk) toolchain.

The project is intentionally independent and does not use Spotify's name, logo, artwork, or service. The current first milestone validates the official XSDK display, text, controller, filesystem, and XEX packaging path.

## Current milestone

The initial UI is a dark, green-accented XMusic 360 browser. It scans `hdd:/Music` and, when no tracks are found there, `usb:/Music` for `.mp3` and `.wav` files. D-pad Up/Down moves through the list, A selects a track placeholder, and Back exits the title cleanly.

Audio decoding and playback are not claimed as complete yet. They will be added as a separate milestone after selecting and validating a decoder that produces Xbox 360 big-endian 48 kHz PCM for the verified XSDK audio queue. This avoids shipping a UI that falsely reports playback.

## Build

Builds run in GitHub Actions using the official XSDK repository. The workflow produces `xmusic360.xex` as an artifact. No local PC build is required for the phone-only workflow.

The console should have a `hdd:/Music` directory or a supported USB music directory. The first real-console smoke test should verify boot, text rendering, controller navigation, folder scanning, and clean exit before audio decoding is introduced.

## Roadmap

1. Verify the initial XEX on real hardware and record console logs.
2. Add a tested MP3 decoder and XSDK audio feeder with correct PowerPC byte-order handling.
3. Add play/pause, seek, track metadata, and a small playback queue.
4. Add AAC/OGG/FLAC only after each decoder is independently tested on the console.
5. Add artwork and playlists from local files without adding network dependencies.

## License

The project code is released for this repository's development under the MIT license. Third-party components retain their own licenses.
