/*
 *  Pictures that are not compressed, as MXF files hold them: 4:2:2 in 8 and 10
 *  bits, red, green and blue in any order, or one component alone. They become
 *  the 4:2:0 of 8 bits that the encoders take. C library only.
 */
#ifndef RAW_VIDEO_H
#define RAW_VIDEO_H

#include <stddef.h>

typedef enum
{
	RAW_NONE = 0,
	RAW_UYVY,              /* 4:2:2 in 8 bits: Cb Y Cr Y */
	RAW_YUYV,              /* Y Cb Y Cr */
	RAW_V210,              /* 4:2:2 in 10 bits, three to a word of 32 */
	RAW_RGB,
	RAW_GREY
} RawKind;

/* how the two fields of an interlaced picture are stored */
#define RAW_MIXED       1  /* row by row */
#define RAW_APART       2  /* one after the other, the upper one first */
#define RAW_APART_LOWER 3

typedef struct
{
	RawKind kind;
	unsigned int width, height;
	int fields;            /* 0 for a progressive picture */
	size_t line;           /* bytes from one row to the next */
	size_t size;           /* bytes of a picture */
	/* the components of a pixel: where they start and how long they are, in bits */
	unsigned int pixel_bits, at[3], bits[3];
} RawVideo;

/* Reads the layout of a pixel: 8 pairs of a letter and a number of bits. */
void raw_set_layout(RawVideo *r, const unsigned char *layout);

/* Sets the size; stored is that of a picture in the file, 0 when it is not
 * known: rows may be longer than what they hold. 0 if this cannot be read. */
int raw_set_size(RawVideo *r, unsigned int width, unsigned int height, int fields, size_t stored);

/* Writes the picture in planes of width, width / 2 and width / 2 columns, both
 * dimensions rounded down to even. For red, green and blue, wide is the full
 * range of levels, and matrix the one of the result, 1, 6 or 9 as in H.273. */
void raw_to_420(const RawVideo *r, const unsigned char *in, int wide, int matrix, unsigned char *out);

#endif
