# mxfdmx

This filter demultiplexes MXF files (.mxf), the container of television production and of digital cinema: MPEG-2, H.264, JPEG 2000, ProRes, DNxHD and DNxHR (VC-3), and DV pictures, each for the decoder of that codec, and PCM sound of 8 to 32 bits. DVCPRO50 and HD, MPEG-4 and uncompressed pictures have no decoder here and are ignored with a message; encrypted files are refused.

## What it does

An MXF file (SMPTE ST 377) is a list of elements, each with a key and a
length: the description of the tracks, and the essence, one element per picture
or one for a whole track. `mxf.c`, in C without any dependency, finds the tracks
and gives the place of each picture in the file; `dmx_mxf.c` hands them to the
session. The codec is recognised from the essence itself, the labels of the
descriptions differing from one maker to the next.

| Pictures | Decoder to name in `with` | Remarks |
|---|---|---|
| MPEG-2: XDCAM, XDCAM HD and HD422, IMX (D-10) | `libmpeg2_1` | from 1.0.12 for 4:2:2 |
| H.264: XAVC, AVC-Intra | none, or an H.264 decoder | goes into the MP4 as it is; the browser may not play 4:2:2 or 10 bits. Files that leave out the parameter sets, as some AVC-Intra do, are not read |
| JPEG 2000: digital cinema, IMF, archives | `openjpeg_1`, and `rgbyuv_1` for RGB and XYZ | from 1.0.12 for more than 8 bits, 4:2:2 and XYZ |
| ProRes | `prores_1` | |
| DV, DVCAM, DVCPRO at 25 Mb/s | `libdv_1` | |
| DNxHD and DNxHR (VC-3) | `dnxhd_1` | from 1.0.2 |
| DVCPRO50, DVCPRO HD, MPEG-4, HEVC, uncompressed | - | ignored, with a message |

The order in which H.264 and MPEG-2 pictures are shown comes from the pictures
for H.264, from the index of the file or from the pictures for MPEG-2.

PCM sound of 8 to 32 bits leaves as 16-bit PCM, mono or stereo. When each
channel has its own track, the first two are the left and the right; 5.1 is
mixed down; the other tracks are left aside. OP-Atom files, one track per file, are
read; the other files of the clip are not looked for. Encrypted files are refused.

A page also names `isobmff_1` and `libx264_1` for a video, and `libopusenc_1`
for its sound:

```html
<video is="universal-video_1" src="clip.mxf" using="mm_solver_1.0.9"
       with="mxfdmx_1;libmpeg2_1;isobmff_1;libx264_1;libopusenc_1" controls></video>
```

## Verification

| Signals | Against | Result |
|---|---|---|
| 17 files written by ffmpeg, 12 from Avid, Sony, Omneon and others (its FATE suite) | ffmpeg | the same bytes, cut at the same places, and the same samples of sound, for every codec of the table |
| 7 H.264 streams with B pictures, one interlaced, one with open groups | the times of the same stream in MP4 | the same order |
| the MP4 that the player makes | ffmpeg's decoding of the source | as many pictures, at the same times |
| 7 DNxHD and DNxHR files, one in OP-Atom | ffmpeg | the same bytes |
| 250,000 damaged files, then 398,000 with DNxHR | address and undefined behaviour sanitizers | no error |

The signals of the test come from `test_signals/tools/gen_mxf_samples.sh`.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute mxfdmx_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
