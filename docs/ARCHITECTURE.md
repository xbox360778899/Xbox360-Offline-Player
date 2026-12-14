# XMusic 360 architecture

## Verified foundation

The project follows the official XSDK sample template: CMake 3.25 or newer, a C17 title target, `xsdk_add_xex(xmusic360)`, `xsdk_gpu_open`, `xsdk_present_open`, `xsdk_present_begin`, `xsdk_gpu_resolve`, `xsdk_present_end`, and `xsdk_text_open`/`xsdk_text_draw`. Controller input uses the verified `XamInputGetState` API and the Back button exits through the normal title loop.

The filesystem layer uses standard directory APIs supported by XSDK. The first scan checks `hdd:/Music` and then `usb:/Music` if the hard-disk folder has no supported entries. The UI currently lists MP3 and WAV filenames only; it does not pretend that selecting a file is playback until the audio path is implemented.

## Xbox 360 constraints

Xbox 360 is big-endian PowerPC. Any decoder added later must be checked before PCM is submitted to XSDK audio. GPU-resolved frame data and audio frame layout must follow the official XSDK documentation. Large stack buffers and unverified GPU writes are avoided.

## Audio milestone boundary

XSDK audio exposes a 48 kHz queue of 256-sample frames across six channels. The next implementation should use a decoder with a clear PCM contract, convert stereo input to the required interleaved frame layout, fill silence on underrun, and log `XsdkAudioStats`. Decoder code must be kept separate from UI and file scanning so it can be tested without changing the stable display loop.

No network, Spotify service, login, or online metadata is part of this project. All future music features must operate on local user-owned files.
