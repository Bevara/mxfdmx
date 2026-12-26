/*
 *  Pictures that are not compressed: see raw_video.h.
 */
#include "raw_video.h"
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;

void raw_set_layout(RawVideo *r, const u8 *l)
{
	u32 at = 0, i, c, found = 0;
	int grey = 0;
	r->kind = RAW_NONE;
	if (!l)
		return;
	for (i = 0; i < 16 && l[i]; i += 2)
	{
		static const char letters[] = "RGB";
		u32 n = l[i + 1];
		if (!n || n > 16)
			return;
		for (c = 0; c < 3; c++)
			if (l[i] == letters[c])
			{
				r->at[c] = at;
				r->bits[c] = n;
				found |= 1u << c;
			}
		if ((l[i] == 'A' || l[i] == 'Y') && !at)
		{
			grey = 1;
			r->bits[0] = found ? r->bits[0] : n;
		}
		at += n;
	}
	r->pixel_bits = at;
	if (!at || at & 7)
		return;
	if (found == 7)
		r->kind = RAW_RGB;
	else if (!found && grey && i == 2)
	{
		/* a matte, for instance */
		r->kind = RAW_GREY;
		r->at[0] = 0;
	}
}

int raw_set_size(RawVideo *r, u32 width, u32 height, int fields, size_t stored)
{
	if (r->kind == RAW_NONE || width < 2 || height < 2 || width > 16384 || height > 16384)
		return 0;
	r->width = width;
	r->height = height;
	r->fields = fields && height >= 4 ? fields : 0;
	switch (r->kind)
	{
	case RAW_UYVY:
	case RAW_YUYV: r->line = (size_t)(width + 1) / 2 * 4; break;
	case RAW_V210: r->line = (size_t)(width + 47) / 48 * 128; break;
	default: r->line = (size_t)width * (r->pixel_bits / 8);
	}
	if (stored)
	{
		size_t least = r->kind == RAW_V210 ? (size_t)(width + 5) / 6 * 16 : r->line;
		if (stored < least * height)
			return 0;
		/* rows filled up to some round number */
		if (stored < r->line * height || (stored % height == 0 && stored / height <= r->line + 256))
			r->line = stored / height;
	}
	r->size = r->line * height;
	return 1;
}

/* The row of the file that holds row y of the picture. */
static const u8 *row(const RawVideo *r, const u8 *in, u32 y)
{
	u32 upper = (r->height + 1) / 2;
	if (r->fields == RAW_APART)
		y = y & 1 ? upper + y / 2 : y / 2;
	else if (r->fields == RAW_APART_LOWER)
		y = y & 1 ? y / 2 : r->height - upper + y / 2;
	return in + y * r->line;
}

/* The two rows of the picture that give row y of the colours: of the same field
 * when there are two. */
static void colour_rows(const RawVideo *r, u32 y, u32 *a, u32 *b)
{
	*a = r->fields ? (y & ~1u) * 2 + (y & 1) : y * 2;
	*b = *a + (r->fields ? 2 : 1);
	if (*b >= r->height)
		*b = *a;
}

/* One of the values of 10 bits, in the order of the file. */
static u32 v210(const u8 *p, u32 i)
{
	const u8 *w = p + i / 3 * 4;
	u32 v = w[0] | (u32)w[1] << 8 | (u32)w[2] << 16 | (u32)w[3] << 24;
	return v >> (i % 3 * 10) & 1023;
}

static u8 round_down(u32 v, int shift)
{
	v = (v + (1u << (shift - 1))) >> shift;
	return (u8)(v > 255 ? 255 : v);
}

/* A component, on 8 bits. */
static int component(const RawVideo *r, const u8 *p, u32 c)
{
	u32 at = r->at[c], n = r->bits[c], shift = 24 - (at & 7) - n, last = (at + n - 1) >> 3;
	u32 v = (u32)p[at >> 3] << 16;
	if (last > at >> 3)
		v |= (u32)p[(at >> 3) + 1] << 8;
	if (last > (at >> 3) + 1)
		v |= p[(at >> 3) + 2];
	v = v >> shift & ((1u << n) - 1);
	return n == 8 ? (int)v : (int)((v * 510 + ((1u << n) - 1)) / (2 * ((1u << n) - 1)));
}

static u8 clip(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void rgb_to_420(const RawVideo *r, const u8 *in, int wide, int matrix, u8 *out)
{
	/* what red and blue weigh in the luminance, in 65536ths */
	int kr = matrix == 1 ? 13933 : matrix == 9 ? 17216 : 19595, kb = matrix == 1 ? 4732 : matrix == 9 ? 3886 : 7471;
	int kg = 65536 - kr - kb;
	/* levels of 0 to 255 go to 16 to 235, and to 16 to 240 for the colours */
	double ys = wide ? 219.0 / 255 : 1, cs = wide ? 224.0 / 255 : 224.0 / 219;
	int y0 = 16, f[3], cb[3], cr[3], i;
	u32 w = r->width & ~1u, h = r->height & ~1u, x, y, step = r->pixel_bits / 8;
	double lead_b = cs / (2 * (1 - kb / 65536.0)), lead_r = cs / (2 * (1 - kr / 65536.0));
	int k[3];
	u8 *cbp = out + (size_t)w * h, *crp = cbp + (size_t)w * h / 4;
	k[0] = kr;
	k[1] = kg;
	k[2] = kb;
	if (!wide)
		y0 = 0;
	for (i = 0; i < 3; i++)
	{
		f[i] = (int)(k[i] * ys + 0.5);
		cb[i] = (int)(((i == 2 ? 65536 : 0) - k[i]) * lead_b + (i == 2 ? 0.5 : -0.5));
		cr[i] = (int)(((i == 0 ? 65536 : 0) - k[i]) * lead_r + (i == 0 ? 0.5 : -0.5));
	}
	for (y = 0; y < h; y++)
	{
		const u8 *p = row(r, in, y);
		for (x = 0; x < w; x++, p += step)
			*out++ = clip(((f[0] * component(r, p, 0) + f[1] * component(r, p, 1) + f[2] * component(r, p, 2) + 32768) >> 16) + y0);
	}
	for (y = 0; y < h / 2; y++)
	{
		u32 ra, rb;
		const u8 *a, *b;
		colour_rows(r, y, &ra, &rb);
		a = row(r, in, ra);
		b = row(r, in, rb);
		for (x = 0; x < w; x += 2)
		{
			/* level with the even columns: they weigh twice their neighbours */
			u32 before = x ? x - 1 : 0;
			int v[3];
			for (i = 0; i < 3; i++)
				v[i] = component(r, a + before * step, i) + 2 * component(r, a + x * step, i) + component(r, a + (x + 1) * step, i) +
				       component(r, b + before * step, i) + 2 * component(r, b + x * step, i) + component(r, b + (x + 1) * step, i);
			*cbp++ = clip((int)((cb[0] * (long long)v[0] + cb[1] * (long long)v[1] + cb[2] * (long long)v[2] + (1 << 18)) >> 19) + 128);
			*crp++ = clip((int)((cr[0] * (long long)v[0] + cr[1] * (long long)v[1] + cr[2] * (long long)v[2] + (1 << 18)) >> 19) + 128);
		}
	}
}

void raw_to_420(const RawVideo *r, const u8 *in, int wide, int matrix, u8 *out)
{
	u32 w = r->width & ~1u, h = r->height & ~1u, x, y, c;
	if (r->kind == RAW_RGB)
	{
		rgb_to_420(r, in, wide, matrix, out);
		return;
	}
	if (r->kind == RAW_GREY)
	{
		for (y = 0; y < h; y++)
		{
			const u8 *p = row(r, in, y);
			for (x = 0; x < w; x++, p += r->pixel_bits / 8)
			{
				int v = component(r, p, 0);
				*out++ = (u8)(wide ? 16 + (v * 219 + 127) / 255 : v);
			}
		}
		memset(out, 128, (size_t)w * h / 2);
		return;
	}
	for (y = 0; y < h; y++)
	{
		const u8 *p = row(r, in, y);
		u32 first = r->kind == RAW_UYVY ? 1 : 0;
		if (r->kind == RAW_V210)
			for (x = 0; x < w; x++)
				*out++ = round_down(v210(p, 2 * x + 1), 2);
		else
			for (x = 0; x < w; x++)
				*out++ = p[2 * x + first];
	}
	for (c = 0; c < 2; c++)
		for (y = 0; y < h / 2; y++)
		{
			u32 ra, rb, first = (r->kind == RAW_YUYV ? 1 : 0) + 2 * c;
			const u8 *a, *b;
			colour_rows(r, y, &ra, &rb);
			a = row(r, in, ra);
			b = row(r, in, rb);
			if (r->kind == RAW_V210)
				for (x = 0; x < w / 2; x++)
					*out++ = round_down(v210(a, 4 * x + 2 * c) + v210(b, 4 * x + 2 * c), 3);
			else
				for (x = 0; x < w / 2; x++)
					*out++ = round_down((u32)a[4 * x + first] + b[4 * x + first], 1);
		}
}
