# mxfdmx

This filter demultiplexes MXF files (.mxf), the container of television production and of digital cinema: MPEG-2, H.264, JPEG 2000, ProRes, DNxHD and DNxHR (VC-3), DV, DVCPRO50 and DVCPRO HD pictures, each for the decoder of that codec, uncompressed pictures, 4:2:2 in 8 and 10 bits or RGB, and PCM sound of 8 to 32 bits. MPEG-4 pictures have no decoder here and are ignored with a message; encrypted files are refused. It also plays the packages of digital cinema (DCP) and of programme masters (IMF), given their asset map (ASSETMAP.xml) or a composition playlist: the reels and the clips follow each other as one programme. This needs a full solver, that fetches the other files of the package. Encrypted and 3D packages are refused.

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
| DVCPRO50, DVCPRO HD | `libdv_1` | from 1.1.0 |
| Uncompressed: 4:2:2 in 8 bits (UYVY, YUYV) and 10 bits (v210), RGB up to 16 bits, one component alone | none | read here, by `raw_video.c`; leaves in 4:2:0, 8 bits |
| DNxHD and DNxHR (VC-3) | `dnxhd_1` | from 1.0.2 |
| MPEG-4, HEVC, uncompressed pictures of other layouts | - | ignored, with a message |

The order in which H.264 and MPEG-2 pictures are shown comes from the pictures
for H.264, from the index of the file or from the pictures for MPEG-2.

PCM sound of 8 to 32 bits leaves as 16-bit PCM, mono or stereo. When each
channel has its own track, the first two are the left and the right; 5.1 is
mixed down; the other tracks are left aside. OP-Atom files, one track per file, are
read; the other files of the clip are not looked for. Encrypted files are refused.

## Packages: DCP and IMF

A film is delivered as a folder: MXF files with pictures only or sound only, and
lists in XML. The page names one of the lists, the asset map or a composition
playlist (CPL), and leaves the folder as it is on the server:

```html
<video is="universal-video_1" src="film/ASSETMAP.xml" using="mm_solver_1.0.17"
       with="mxfdmx_1;openjpeg_1;rgbyuv_1;isobmff_1;libx264_1;libopusenc_1" controls></video>
```

`package.c`, also in C alone, reads the lists; `dmx_package.c` asks the session
for each file when its turn comes, one of pictures and one of sound at a time,
and cuts them to the picture and to the sample.

- **Read:** DCP of SMPTE and Interop, IMF; reels, segments, entry points, clips
  repeated or counted in samples. From an asset map, the first playlist is played.
- **Sound:** the first track of the composition. Of more than six channels, the
  first six are taken as 5.1 and mixed down.
- **Left aside:** subtitles, markers, the other tracks, the hashes of the packing
  list. A file that is missing gives silence, or a hole in the pictures.
- **Refused:** encrypted packages and 3D.
- **Solver:** a full one. The minimal solvers only fetch the file that the page
  names.
- Each file is held whole in memory while it plays: this is for trailers and
  short masters, not for the reels of a feature film.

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
| the lists of 244 packages, of Netflix's Photon and of ffmpeg | Python's XML reader | the same files, clips and times; the three that differ break the standard |
| 2 packages of ffmpeg's FATE suite, 3 generated ones | their playlist, applied by hand to the files | every picture at its place, the sound the same on the sample |
| a 4K master of Netflix (Meridian) | its playlist | 40 pictures and their sound, for the right time |
| 48,000 damaged lists | address and undefined behaviour sanitizers | no error |

The signals of the test come from `test_signals/tools/gen_mxf_samples.sh` and
`gen_package_samples.py`.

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
