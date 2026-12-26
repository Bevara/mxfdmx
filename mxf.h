/*
 *  MXF reader - finds the pictures and the sound of an MXF file (SMPTE 377),
 *  the container of television production, without decoding them.
 *
 *  C library only, so that it can be tried without GPAC. The whole file is in
 *  memory; the pictures are given as places in it, never copied.
 */
#ifndef MXF_H
#define MXF_H

#include <stddef.h>
#include "raw_video.h"

typedef enum
{
	MXF_NONE = 0,
	MXF_MPEG2,
	MXF_AVC,
	MXF_J2K,
	MXF_PRORES,
	MXF_DV,
	MXF_DNXHD,
	MXF_DVCPRO,            /* DV at 50 and 100 Mb/s */
	MXF_RAW,               /* not compressed: see raw_video.h */
	/* known, and not decoded here */
	MXF_HEVC,
	MXF_MPEG4,
	MXF_AVC_BARE,
	MXF_OTHER
} MxfCodec;

typedef enum { MXF_YCC = 0, MXF_RGB, MXF_XYZ } MxfColour;

#define MXF_OK             0
#define MXF_ERR_MEMORY    -1
#define MXF_ERR_BITSTREAM -2
#define MXF_ERR_ENCRYPTED -3
#define MXF_ERR_EMPTY     -4   /* no essence: it is in other files */

typedef struct
{
	size_t at, size;
	long long shown;       /* when, in pictures; the stored order differs with B pictures */
} MxfPicture;

typedef struct
{
	unsigned int number;   /* of the track, the end of the key of its elements */
	int channels, bits;    /* of the file */
	unsigned int rate;
	int aes3;              /* D-10: 8 channels of 32 bits, whatever is used */
	int big_endian;
	size_t block;          /* bytes for a sample of all the channels */
	MxfPicture *seg;       /* the pieces of the sound, in order */
	size_t nseg, cseg;
	size_t cur, cur_at;    /* the next sample to read */
} MxfSound;

typedef struct
{
	/* the pictures */
	MxfCodec codec;
	unsigned int width, height;
	unsigned int fps_num, fps_den;
	unsigned int aspect_num, aspect_den;   /* of the whole picture, 0 when unknown */
	MxfColour colour;                      /* what JPEG 2000 does not say itself */
	int range;                             /* of the levels: 0 unknown, 1 of video, 2 full */
	int matrix;                            /* of the colours, numbered as in H.273; 0 unknown */
	RawVideo raw;                          /* when they are not compressed */
	unsigned int prores;                   /* chroma format: 2 for 4:2:2, 3 for 4:4:4 */
	MxfPicture *pic;
	size_t npic, cpic;
	int reordered;                         /* the times come from the file */
	/* the sound: up to two tracks, of which the output is made */
	MxfSound snd[2];
	int nsnd;
	int cinema;                            /* the channels are those of a cinema: 5.1 first */
	int out_channels;                      /* 0 without sound, 1 or 2 */
	const char *skipped_sound;             /* why there is none, or NULL */
	int more_sound;                        /* tracks left aside */
	const unsigned char *data;
	size_t size;
} Mxf;

int mxf_open(Mxf *m, const unsigned char *data, size_t size);
void mxf_close(Mxf *m);
const char *mxf_codec_name(MxfCodec codec);

/* Reads up to n samples (of out_channels values) as 16-bit integers in the
 * order of the machine; the number read is returned, 0 at the end. */
size_t mxf_read_sound(Mxf *m, short *out, size_t n);

/* Goes to a sample, from which the reading will go on. */
void mxf_seek_sound(Mxf *m, unsigned long long sample);

/* The next H.264 unit from *at, without its start code; its size, 0 at the end. */
size_t mxf_next_unit(const unsigned char *p, size_t n, size_t *at, const unsigned char **unit);

/* The number of bytes before the first partition, or -1: data may be the
 * beginning of the file only. */
long mxf_find_start(const unsigned char *data, size_t size);

#endif
