# dr_wav

This directory contains the vendored single-header `dr_wav.h` from:

- Upstream: https://github.com/mackron/dr_libs
- Pinned source commit: `dfbebc36e7a17a0f9511798c1bd77d96f0e74413`
- Version in the header: dr_wav v0.14.7
- License: public domain or MIT-0, as stated in the header.

XMusic 360 uses `drwav_read_pcm_frames_s16()` to convert supported WAV samples to signed interleaved PCM before resampling them into the verified XSDK 48 kHz, six-channel audio frame format.
