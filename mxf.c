/*
 *  MXF reader - see mxf.h. C library only.
 *
 *  An MXF file is a list of elements: a 16-byte key, a length, a value. Some
 *  hold the metadata, sets of tagged values that refer to one another by
 *  16-byte identifiers; the others hold the essence, a picture or the sound that
 *  goes with it, or a whole track in one element ("clip wrapping"). The last
 *  four bytes of the key of an essence element are the number of its track.
 */

#include <stdlib.h>
#include <string.h>

#include "mxf.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

#define RUN_IN      65536     /* bytes allowed before the first partition */
#define MAX_TRACKS  64
#define MAX_SETS    200000

static u32 rd16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static u32 rd32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 rd64(const u8 *p) { return (u64)rd32(p) << 32 | rd32(p + 4); }

/* What the second half of a metadata key ends with. */
enum
{
	SET_SEQUENCE = 0x0F, SET_SOURCE_PACKAGE = 0x37, SET_MULTIPLE = 0x44, SET_STATIC_TRACK = 0x3A, SET_TRACK = 0x3B
};

typedef struct
{
	const u8 *id;       /* its own 16 bytes, NULL if missing */
	const u8 *p;
	size_t size;
	int type;
} Set;

typedef struct
{
	u32 number;
	size_t elements;
	size_t first, first_size;
	u64 bytes;
	int kind;           /* 0x05 pictures, 0x06 sound, 0x07 data, 0x08 both */
} Track;

typedef struct
{
	Set *set;
	size_t nset, cset;
	Track track[MAX_TRACKS];
	int ntrack;
	signed char *offset;       /* of each picture shown, where it is stored */
	unsigned char *known;
	size_t noffset;
	u32 edit_unit;             /* bytes of a picture when all are the same */
	int encrypted;
	long *patience;            /* comparisons left, for files made to last */
} Reader;

const char *mxf_codec_name(MxfCodec codec)
{
	switch (codec)
	{
	case MXF_MPEG2: return "MPEG-2";
	case MXF_AVC: return "H.264";
	case MXF_J2K: return "JPEG 2000";
	case MXF_PRORES: return "ProRes";
	case MXF_DV: return "DV";
	case MXF_DNXHD: return "DNxHD (VC-3)";
	case MXF_MPEG4: return "MPEG-4 Visual";
	case MXF_HEVC: return "HEVC";
	case MXF_DVCPRO: return "DVCPRO50 or DVCPRO HD";
	case MXF_RAW: return "uncompressed video";
	case MXF_AVC_BARE: return "H.264 without its parameter sets (AVC-Intra)";
	default: return "a codec that is not recognised";
	}
}

/* ------------------------------------------------------------------------- */
/* Elements                                                                  */
/* ------------------------------------------------------------------------- */

static const u8 smpte[4] = {0x06, 0x0E, 0x2B, 0x34};

/* The first 13 bytes of a partition pack, but the version in byte 7. */
static int is_partition(const u8 *k)
{
	static const u8 a[7] = {0x06, 0x0E, 0x2B, 0x34, 0x02, 0x05, 0x01}, b[5] = {0x0D, 0x01, 0x02, 0x01, 0x01};
	return !memcmp(k, a, 7) && !memcmp(k + 8, b, 5) && k[13] >= 2 && k[13] <= 4;
}

long mxf_find_start(const u8 *data, size_t size)
{
	size_t i;
	for (i = 0; i + 16 <= size && i <= RUN_IN; i++)
		if (data[i] == 6 && is_partition(data + i) && data[i + 13] == 2)
			return (long)i;
	return -1;
}

/* Reads the key and length at *at; returns the value, *at is after it. A value
 * cut by the end of the file is given shorter. NULL at the end. */
static const u8 *element(const u8 *data, size_t size, size_t *at, const u8 **key, size_t *length)
{
	size_t p = *at, n;
	u64 len;
	if (p > size || size - p < 17)
		return NULL;
	*key = data + p;
	p += 16;
	len = data[p++];
	if (len & 0x80)
	{
		n = len & 0x7F;
		if (!n || n > 8 || size - p < n)
			return NULL;
		for (len = 0; n--;)
			len = len << 8 | data[p++];
	}
	if (len > size - p)
		len = size - p;
	*length = (size_t)len;
	*at = p + (size_t)len;
	return data + p;
}

static int grow(void **array, size_t *cap, size_t count, size_t item)
{
	void *p;
	size_t want;
	if (count < *cap)
		return 1;
	want = *cap ? *cap * 2 : 64;
	if (want > (size_t)-1 / 2 / item)
		return 0;
	p = realloc(*array, want * item);
	if (!p)
		return 0;
	*array = p;
	*cap = want;
	return 1;
}

static int add_piece(MxfPicture **a, size_t *n, size_t *c, size_t at, size_t size)
{
	if (!grow((void **)a, c, *n, sizeof(**a)))
		return 0;
	(*a)[*n].at = at;
	(*a)[*n].size = size;
	(*a)[*n].shown = (long long)*n;
	(*n)++;
	return 1;
}

/* ------------------------------------------------------------------------- */
/* Metadata                                                                  */
/* ------------------------------------------------------------------------- */

/* The value of a tag in a set: two bytes for the tag, two for the length. */
static const u8 *tag(const Set *s, u32 name, size_t least)
{
	size_t at = 0;
	while (s && s->size - at >= 4)
	{
		size_t len = rd16(s->p + at + 2);
		if (len > s->size - at - 4)
			break;
		if (rd16(s->p + at) == name)
			return len >= least ? s->p + at + 4 : NULL;
		at += 4 + len;
	}
	return NULL;
}

static size_t tag_size(const u8 *value) { return value ? rd16(value - 2) : 0; }

/* The metadata may be written again further in the file, more complete: the
 * last copy is the one to read. */
static const Set *find_set(const Reader *r, const u8 *id)
{
	size_t i;
	if (id)
		for (i = r->nset; i-- && --*r->patience > 0;)
			if (r->set[i].id && !memcmp(r->set[i].id, id, 16))
				return &r->set[i];
	return NULL;
}

/* The items of a batch: their number, their size, the items. */
static const u8 *batch(const Set *s, u32 name, size_t *n)
{
	const u8 *v = tag(s, name, 8);
	*n = 0;
	if (!v || rd32(v + 4) != 16)
		return NULL;
	*n = rd32(v);
	if (*n > (tag_size(v) - 8) / 16)
		*n = (tag_size(v) - 8) / 16;
	return v + 8;
}

/* The track with this number, and what describes it. */
static const Set *describe(const Reader *r, u32 number, const Set **track)
{
	size_t i, j, k, n, nd;
	*track = NULL;
	for (i = r->nset; i--;)
	{
		const Set *pkg = &r->set[i], *d;
		const u8 *ref, *sub;
		if (pkg->type != SET_SOURCE_PACKAGE)
			continue;
		ref = batch(pkg, 0x4403, &n);
		for (j = 0; j < n; j++)
		{
			const Set *t = find_set(r, ref + 16 * j);
			const u8 *v = tag(t, 0x4804, 4), *id = tag(t, 0x4801, 4), *link;
			if (!t || (t->type != SET_TRACK && t->type != SET_STATIC_TRACK) || !v || rd32(v) != number)
				continue;
			d = find_set(r, tag(pkg, 0x4701, 16));
			if (!d)
				continue;
			*track = t;
			if (d->type != SET_MULTIPLE)
				return d;
			sub = batch(d, 0x3F01, &nd);
			for (k = 0; k < nd; k++)
			{
				const Set *s = find_set(r, sub + 16 * k);
				link = tag(s, 0x3006, 4);
				if (link && id && rd32(link) == rd32(id))
					return s;
			}
			return NULL;
		}
	}
	return NULL;
}

static void index_segment(Reader *r, const u8 *p, size_t size)
{
	Set s = {NULL, p, size, 0};
	const u8 *v = tag(&s, 0x3F05, 4), *e = tag(&s, 0x3F0A, 8), *first = tag(&s, 0x3F0C, 8);
	size_t n, len, i;
	u64 start = first ? rd64(first) : 0;
	if (v && rd32(v))
		r->edit_unit = rd32(v);
	if (!e)
		return;
	n = rd32(e);
	len = rd32(e + 4);
	if (len < 11 || n > (tag_size(e) - 8) / len || start > 100000000)
		return;
	if (start + n > r->noffset)
	{
		size_t want = (size_t)(start + n);
		void *a = realloc(r->offset, want), *b;
		if (!a)
			return;
		r->offset = a;
		b = realloc(r->known, want);
		if (!b)
			return;
		r->known = b;
		memset(r->known + r->noffset, 0, want - r->noffset);
		r->noffset = want;
	}
	for (i = 0; i < n; i++)
	{
		r->offset[start + i] = (signed char)e[8 + i * len];
		r->known[start + i] = 1;
	}
}

static Track *track_of(Reader *r, u32 number, int kind)
{
	int i;
	for (i = 0; i < r->ntrack; i++)
		if (r->track[i].number == number)
			return &r->track[i];
	if (r->ntrack == MAX_TRACKS)
		return NULL;
	memset(&r->track[r->ntrack], 0, sizeof(Track));
	r->track[r->ntrack].number = number;
	r->track[r->ntrack].kind = kind;
	return &r->track[r->ntrack++];
}

/* 06.0e.2b.34.01.02.01.xx.0d.01.03.01, then the kind and the track; Avid has
 * its own for what the standard did not cover. */
static int is_essence(const u8 *k)
{
	static const u8 a[4] = {0x0D, 0x01, 0x03, 0x01}, avid[4] = {0x0E, 0x04, 0x03, 0x01};
	return !memcmp(k, smpte, 4) && k[4] == 0x01 && k[5] == 0x02 && k[6] == 0x01 && (!memcmp(k + 8, a, 4) || !memcmp(k + 8, avid, 4));
}

static int scan(Reader *r, const u8 *data, size_t size, size_t at)
{
	const u8 *k, *v;
	size_t len;
	while ((v = element(data, size, &at, &k, &len)))
	{
		/* makers add elements of their own, to be passed over */
		if (memcmp(k, smpte, 4))
			continue;
		if (is_essence(k))
		{
			Track *t = track_of(r, rd32(k + 12), k[12] & 0x0F);
			if (t && len)
			{
				if (!t->elements++)
				{
					t->first = (size_t)(v - data);
					t->first_size = len;
				}
				t->bytes += len;
			}
		}
		else if (k[4] == 0x02 && k[5] == 0x04 && k[8] == 0x0D && k[10] == 0x03 && k[12] == 0x02 && k[13] == 0x7E)
			r->encrypted = 1;
		else if (k[4] == 0x02 && k[5] == 0x53 && k[8] == 0x0D && k[9] == 0x01)
		{
			if (k[10] == 0x02 && k[11] == 0x01 && k[12] == 0x01 && k[13] == 0x10)
				index_segment(r, v, len);
			else if (k[10] == 0x01 && r->nset < MAX_SETS)
			{
				Set *s;
				if (!grow((void **)&r->set, &r->cset, r->nset, sizeof(Set)))
					return MXF_ERR_MEMORY;
				s = &r->set[r->nset++];
				s->p = v;
				s->size = len;
				s->type = k[14];
				s->id = tag(s, 0x3C0A, 16);
			}
		}
	}
	return MXF_OK;
}

/* ------------------------------------------------------------------------- */
/* Pictures                                                                  */
/* ------------------------------------------------------------------------- */

/* The next 00 00 01 at or after i, or n. */
static size_t start_code(const u8 *p, size_t n, size_t i)
{
	for (; i + 3 < n; i++)
		if (!p[i] && !p[i + 1] && p[i + 2] == 1)
			return i;
	return n;
}

/* Where the JPEG 2000 codestream starts in a picture; n if nowhere. */
static size_t codestream(const u8 *p, size_t n)
{
	size_t i;
	for (i = 0; i + 4 <= n; i++)
		if (p[i] == 0xFF && p[i + 1] == 0x4F && p[i + 2] == 0xFF && p[i + 3] == 0x51)
			return i;
	return n;
}

/* The header of a picture, or of a field, of VC-3: DNxHD and DNxHR. The size of
 * the header grows with the height in the third version. */
static int vc3_header(const u8 *p, size_t n)
{
	u32 size;
	if (n < 0x280 || p[0] || p[1])
		return 0;
	size = rd16(p + 2);
	return p[4] == 3 ? size >= 0x280 && size <= 0x2170 && !(size & 3) : size == 0x280 && (p[4] == 1 || p[4] == 2);
}

/* A frame of DV: its size in bytes, 0 when the format is not known. The type of
 * the video is in the block that describes it. */
static u32 dv_frame(const u8 *p, size_t n, u32 *width, u32 *height)
{
	u32 half = p[3] & 0x80 ? 1 : 0, type = n >= 480 ? p[451] & 0x1F : 0, one = half ? 144000 : 120000;
	*width = 720;
	*height = half ? 576 : 480;
	switch (type)
	{
	case 0x04: return one * 2;
	case 0x14:
		*width = half ? 1440 : 1280;
		*height = 1080;
		return one * 4;
	case 0x18:
		*width = 960;
		*height = 720;
		return one * 2;
	default: return one;
	}
}

/* The essence says what it is: labels differ from one maker to the next. */
static MxfCodec recognise(const u8 *p, size_t n)
{
	size_t i;
	if (n < 16)
		return MXF_OTHER;
	/* some writers put a whole JP2 file for each picture */
	if (!memcmp(p, "\0\0\0\14jP  ", 8))
		return MXF_J2K;
	if (p[0] == 0xFF && p[1] == 0x4F && p[2] == 0xFF && p[3] == 0x51)
		return MXF_J2K;
	if (!memcmp(p + 4, "icpf", 4))
		return MXF_PRORES;
	if ((p[0] & 0xE0) == 0 && p[0] == 0x1F && p[1] == 0x07 && p[2] == 0 && n >= 480 && (p[3] & 0x7F) == 0x3F)
	{
		u32 w, h;
		return dv_frame(p, n, &w, &h) > 144000 ? MXF_DVCPRO : MXF_DV;
	}
	if (vc3_header(p, n))
		return MXF_DNXHD;
	n = n < 65536 ? n : 65536;
	for (i = start_code(p, n, 0); i + 5 < n; i = start_code(p, n, i + 3))
	{
		u8 c = p[i + 3];
		if (c == 0x00)
		{
			/* a picture, unless it is an object of MPEG-4 Visual */
			size_t next = start_code(p, n, i + 3);
			c = next + 5 < n ? p[next + 3] : 0;
			return c == 0xB5 || c == 0xB2 || c == 0x01 ? MXF_MPEG2 : MXF_MPEG4;
		}
		if (c == 0xB0 || c == 0xB6)
			return MXF_MPEG4;
		if (c == 0xB3 || c == 0xB8)
		{
			/* B3 is also a group of pictures of MPEG-4 Visual */
			size_t next = start_code(p, n, i + 3);
			return next + 5 < n && p[next + 3] == 0xB6 ? MXF_MPEG4 : MXF_MPEG2;
		}
		if (!(c & 0x80))
		{
			if ((c & 31) == 9 || (c & 31) == 7)
				return MXF_AVC;
			if ((c >> 1) >= 32 && (c >> 1) <= 35)
				return MXF_HEVC;
		}
		/* H.264 may begin with a message */
		if (c != 6)
			break;
	}
	return MXF_OTHER;
}

/* ------------------------------------------------------------------------- */
/* H.264 headers                                                             */
/* ------------------------------------------------------------------------- */

typedef struct
{
	const u8 *p;
	size_t n, at;      /* bytes */
	int bit, zeros;
	int over;
} Bits;

static u32 bit(Bits *b)
{
	u32 v;
	if (b->bit == 8)
	{
		b->zeros = b->p[b->at] ? 0 : b->zeros + 1;
		b->at++;
		b->bit = 0;
		/* 00 00 03: the 3 only keeps start codes away */
		if (b->zeros >= 2 && b->at < b->n && b->p[b->at] == 3)
		{
			b->at++;
			b->zeros = 0;
		}
	}
	if (b->at >= b->n)
	{
		b->at = b->n;
		b->bit = 0;
		b->over = 1;
		return 0;
	}
	v = b->p[b->at] >> (7 - b->bit) & 1;
	b->bit++;
	return v;
}

static u32 bits(Bits *b, int n)
{
	u32 v = 0;
	while (n--)
		v = v << 1 | bit(b);
	return v;
}

static u32 golomb(Bits *b)
{
	int n = 0;
	while (!bit(b))
		if (++n > 31 || b->over)
		{
			b->over = 1;
			return 0;
		}
	return ((u32)1 << n) - 1 + bits(b, n);
}

static int golomb_signed(Bits *b)
{
	u32 v = golomb(b);
	return v & 1 ? (int)((v + 1) / 2) : -(int)(v / 2);
}

typedef struct
{
	int ok, planes, frame_bits, order_type, order_bits, frames_only;
	u32 width, height;
} Sps;

static void read_sps(Sps *s, const u8 *p, size_t n)
{
	Bits b = {p, n, 0, 0, 0, 0};
	u32 profile = bits(&b, 8), format = 1, i, j, count, w, h, crop[4] = {0, 0, 0, 0}, cx, cy;
	memset(s, 0, sizeof(*s));
	bits(&b, 16);
	golomb(&b);
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 || profile == 118 || profile == 128)
	{
		format = golomb(&b);
		if (format == 3)
			s->planes = (int)bit(&b);
		golomb(&b);
		golomb(&b);
		bit(&b);
		if (bit(&b))
			for (i = 0; i < (format == 3 ? 12u : 8u); i++)
				if (bit(&b))
				{
					int last = 8, next = 8;
					for (j = 0; j < (i < 6 ? 16u : 64u) && !b.over; j++)
					{
						if (next)
							next = (last + golomb_signed(&b)) & 255;
						if (next)
							last = next;
					}
				}
	}
	s->frame_bits = (int)golomb(&b) + 4;
	s->order_type = (int)golomb(&b);
	if (!s->order_type)
		s->order_bits = (int)golomb(&b) + 4;
	else if (s->order_type == 1)
	{
		bit(&b);
		golomb(&b);
		golomb(&b);
		count = golomb(&b);
		for (i = 0; i < count && !b.over; i++)
			golomb(&b);
	}
	golomb(&b);
	bit(&b);
	w = golomb(&b) + 1;
	h = golomb(&b) + 1;
	s->frames_only = (int)bit(&b);
	if (!s->frames_only)
		bit(&b);
	bit(&b);
	if (bit(&b))
		for (i = 0; i < 4; i++)
			crop[i] = golomb(&b);
	if (b.over || s->frame_bits > 16 || s->order_bits > 16 || w > 1024 || h > 1024)
		return;
	w *= 16;
	h *= s->frames_only ? 16 : 32;
	cx = format == 1 || format == 2 ? 2 : 1;
	cy = (format == 1 ? 2 : 1) * (s->frames_only ? 1 : 2);
	for (i = 0; i < 4; i++)
		if (crop[i] > 16384)
			return;
	if ((crop[0] + crop[1]) * cx >= w || (crop[2] + crop[3]) * cy >= h)
		return;
	s->width = w - (crop[0] + crop[1]) * cx;
	s->height = h - (crop[2] + crop[3]) * cy;
	s->ok = 1;
}

size_t mxf_next_unit(const u8 *p, size_t n, size_t *at, const u8 **unit)
{
	size_t i = start_code(p, n, *at), next, end;
	if (i >= n)
		return 0;
	next = start_code(p, n, i + 3);
	*at = next;
	*unit = p + i + 3;
	end = next;
	/* zeros before the next start code belong to it, or are filling */
	while (end > i + 3 && !p[end - 1])
		end--;
	return end - (i + 3);
}

typedef struct
{
	size_t index;
	u32 group;
	long long order;
} Order;

static int by_order(const void *a, const void *b)
{
	const Order *x = a, *y = b;
	if (x->group != y->group)
		return x->group < y->group ? -1 : 1;
	if (x->order != y->order)
		return x->order < y->order ? -1 : 1;
	return x->index < y->index ? -1 : x->index > y->index;
}

/* The order of H.264 pictures is in their own headers. */
static int times_from_avc(Mxf *m)
{
	Sps s;
	Order *o = malloc((m->npic ? m->npic : 1) * sizeof(*o));
	size_t i;
	u32 group = 0;
	long long high = 0, before = 0;
	int ok = o != NULL;
	memset(&s, 0, sizeof(s));
	for (i = 0; i < m->npic && ok; i++)
	{
		const u8 *p = m->data + m->pic[i].at, *u;
		size_t at = 0, n;
		int found = 0;
		while (!found && (n = mxf_next_unit(p, m->pic[i].size, &at, &u)))
		{
			int type = u[0] & 31;
			if (type == 7)
				read_sps(&s, u + 1, n - 1);
			else if (type == 1 || type == 5)
			{
				Bits b = {u + 1, n - 1, 0, 0, 0, 0};
				long long low, half;
				if (!s.ok || s.order_type)
					break;
				golomb(&b);
				golomb(&b);
				golomb(&b);
				if (s.planes)
					bits(&b, 2);
				bits(&b, s.frame_bits);
				if (!s.frames_only && bit(&b))
					bit(&b);
				if (type == 5)
				{
					golomb(&b);
					group++;
					high = before = 0;
				}
				low = bits(&b, s.order_bits);
				half = (long long)1 << (s.order_bits - 1);
				if (low < before && before - low >= half)
					high += 2 * half;
				else if (low > before && low - before > half)
					high -= 2 * half;
				o[i].index = i;
				o[i].group = group;
				o[i].order = high + low;
				/* counted from the last picture others refer to */
				if (u[0] >> 5 & 3)
					before = low;
				else if (low < before && before - low >= half)
					high -= 2 * half;
				else if (low > before && low - before > half)
					high += 2 * half;
				found = !b.over;
				break;
			}
		}
		ok = found;
	}
	if (ok)
	{
		qsort(o, m->npic, sizeof(*o), by_order);
		for (i = 0; i < m->npic; i++)
			m->pic[o[i].index].shown = (long long)i;
	}
	free(o);
	return ok;
}

/* ------------------------------------------------------------------------- */

/* The size of the pictures, from the first one; the descriptor otherwise. */
static void picture_size(Mxf *m, const u8 *p, size_t n)
{
	size_t i;
	const u8 *u;
	switch (m->codec)
	{
	case MXF_AVC:
	{
		size_t at = 0, len;
		Sps s;
		m->codec = MXF_AVC_BARE;
		while ((len = mxf_next_unit(p, n, &at, &u)))
			if ((u[0] & 31) == 7)
			{
				read_sps(&s, u + 1, len - 1);
				if (s.ok)
				{
					m->codec = MXF_AVC;
					m->width = s.width;
					m->height = s.height;
				}
				break;
			}
			else if ((u[0] & 31) == 1 || (u[0] & 31) == 5)
				break;
		break;
	}
	case MXF_J2K:
		i = codestream(p, n);
		if (i < n)
		{
			/* a JP2 file names its colours: 16 for red, green and blue */
			size_t k;
			for (k = 4; k + 11 <= i; k++)
				if (!memcmp(p + k, "colr", 4) && p[k + 4] == 1)
				{
					u32 space = rd32(p + k + 7);
					if (space == 16 || space == 17)
						m->colour = MXF_RGB;
					else if (space == 18)
						m->colour = MXF_YCC;
					break;
				}
		}
		p += i;
		n -= i;
		if (n >= 24)
		{
			size_t k;
			/* grey is not luminance with its differences */
			if (n >= 42 && rd16(p + 40) < 3)
				m->colour = MXF_RGB;
			/* the marker of the coding style: a colour transform is for red,
			 * green and blue, whatever the description says */
			for (k = 2; k + 9 < n && p[k] == 0xFF; k += 2 + rd16(p + k + 2))
				if (p[k + 1] == 0x52 && p[k + 8] == 1 && m->colour == MXF_YCC)
					m->colour = MXF_RGB;
			/* the profiles of digital cinema are for XYZ colours only */
			if (rd16(p + 6) == 3 || rd16(p + 6) == 4)
				m->colour = MXF_XYZ;
			m->width = rd32(p + 8) - rd32(p + 16);
			m->height = rd32(p + 12) - rd32(p + 20);
		}
		break;
	case MXF_PRORES:
		if (n >= 21)
		{
			m->width = rd16(p + 16);
			m->height = rd16(p + 18);
			m->prores = p[20] >> 6;
		}
		break;
	case MXF_DNXHD:
		if (n >= 0x280)
		{
			u32 cid = rd32(p + 0x28), rows = rd16(p + 0x16C);
			m->height = rd16(p + 0x18);
			m->width = rd16(p + 0x1A);
			/* these profiles store fewer columns than they announce */
			if (cid == 1244 || cid == 1259 || cid == 1260)
				m->width = 1440;
			else if (cid == 1258)
				m->width = 960;
			/* the height is that of one field */
			if ((p[5] & 2) && (m->height + 15) >> 4 == rows)
				m->height *= 2;
		}
		break;
	case MXF_DV:
	case MXF_DVCPRO:
		dv_frame(p, n, &m->width, &m->height);
		break;
	case MXF_MPEG2:
		for (i = start_code(p, n, 0); i + 7 < n; i = start_code(p, n, i + 3))
			if (p[i + 3] == 0xB3)
			{
				u32 e;
				m->width = (u32)p[i + 4] << 4 | p[i + 5] >> 4;
				m->height = (u32)(p[i + 5] & 15) << 8 | p[i + 6];
				/* the sequence extension has two more bits for each */
				e = (u32)start_code(p, n, i + 7);
				if (e + 9 < n && p[e + 3] == 0xB5 && p[e + 4] >> 4 == 1)
				{
					m->width |= (u32)(p[e + 5] & 1) << 13 | (u32)(p[e + 6] >> 7) << 12;
					m->height |= (u32)(p[e + 6] >> 5 & 3) << 12;
				}
				break;
			}
		break;
	default: break;
	}
}

/* Pictures that are not compressed are known by their description only. */
static void describe_raw(Mxf *m, const Set *d, size_t first_size, int whole)
{
	static const u8 none[4] = {0x04, 0x01, 0x02, 0x01};
	const u8 *v = tag(d, 0x3201, 16), *lines;
	int code = 0, fields = 0;
	u32 depth, across, down;
	if (!d || (d->type != 0x28 && d->type != 0x29))
		return;
	/* labels of the uncompressed family, 7F when it goes without saying; what
	 * Avid calls 1:1 has a layout of its own */
	if (v && (v[0] || v[8]))
	{
		if (memcmp(v, smpte, 4) || memcmp(v + 8, none, 4))
			return;
		if (v[12] == 0x01 && v[13] == 0x02)
			code = v[14] << 8 | v[15];
	}
	if ((v = tag(d, 0x320C, 1)))
	{
		fields = *v == 1 ? RAW_APART : *v == 3 ? RAW_MIXED : 0;
		/* the numbers of the first lines of both fields tell which is above */
		if (fields == RAW_APART && (lines = tag(d, 0x320D, 16)) && rd32(lines) == 2)
		{
			u32 a = rd32(lines + 8), b = rd32(lines + 12), total = m->height > 576 ? 1125 : m->height > 500 ? 625 : 525;
			if (b > a && 2 * (b - a) < total)
				fields = RAW_APART_LOWER;
		}
	}
	if (d->type == 0x29)
		raw_set_layout(&m->raw, tag(d, 0x3401, 16));
	else
	{
		v = tag(d, 0x3301, 4);
		depth = v ? rd32(v) : 8;
		v = tag(d, 0x3302, 4);
		across = v ? rd32(v) : 2;
		v = tag(d, 0x3308, 4);
		down = v ? rd32(v) : 1;
		if (across != 2 || down != 1)
			return;
		m->raw.kind = code == 0x0102 ? RAW_YUYV : code == 0x0201 || depth == 10 ? RAW_V210 : depth == 8 ? RAW_UYVY : RAW_NONE;
	}
	if (raw_set_size(&m->raw, m->width, m->height, fields, whole ? 0 : first_size))
		m->codec = MXF_RAW;
}

static u32 raw_edit_unit(const Mxf *m, const Reader *r)
{
	return r->edit_unit >= m->raw.size ? r->edit_unit : (u32)m->raw.size;
}

/* Cuts a track stored in one element. */
static int cut_pictures(Mxf *m, const Reader *r, size_t at, size_t size)
{
	const u8 *p = m->data + at;
	size_t i = 0, from = 0;
	int seen = 0;
	u32 w, h;
	u32 step = m->codec == MXF_DV || m->codec == MXF_DVCPRO ? dv_frame(p, size, &w, &h) :
	           m->codec == MXF_RAW ? raw_edit_unit(m, r) : m->codec == MXF_AVC ? r->edit_unit : 0;
	if (step)
	{
		for (i = 0; i < size; i += step)
			if (!add_piece(&m->pic, &m->npic, &m->cpic, at + i, size - i < step ? size - i : step))
				return MXF_ERR_MEMORY;
		return MXF_OK;
	}
	if (m->codec == MXF_PRORES)
	{
		/* each begins with its size; what lies between is filling */
		while (size - i >= 8)
		{
			size_t len = rd32(p + i);
			if (memcmp(p + i + 4, "icpf", 4) || len < 8)
			{
				i++;
				continue;
			}
			if (len > size - i)
				len = size - i;
			if (!add_piece(&m->pic, &m->npic, &m->cpic, at + i, len))
				return MXF_ERR_MEMORY;
			i += len;
		}
		return MXF_OK;
	}
	if (m->codec == MXF_DNXHD)
	{
		/* at each header like the first one: a second field has the other parity */
		for (i = 0x280; i <= size; i++)
			if (size - i < 0x280 || (!p[i] && !memcmp(p + i, p, 6) && !memcmp(p + i + 0x18, p + 0x18, 4) && !memcmp(p + i + 0x28, p + 0x28, 4)))
			{
				size_t end = size - i < 0x280 ? size : i;
				if (!add_piece(&m->pic, &m->npic, &m->cpic, at + from, end - from))
					return MXF_ERR_MEMORY;
				if (end == size)
					break;
				from = i;
				i += 0x27F;
			}
		return MXF_OK;
	}
	if (m->codec == MXF_J2K)
	{
		for (i = 4; i <= size; i++)
			if (i + 4 > size || (p[i] == 0xFF && p[i + 1] == 0x4F && p[i + 2] == 0xFF && p[i + 3] == 0x51))
			{
				size_t end = i + 4 > size ? size : i;
				if (!add_piece(&m->pic, &m->npic, &m->cpic, at + from, end - from))
					return MXF_ERR_MEMORY;
				from = i;
				if (end == size)
					break;
			}
		return MXF_OK;
	}
	/* MPEG-2 and H.264: a picture begins with the first header after the data
	 * of the previous one */
	for (i = start_code(p, size, 0); i < size; i = start_code(p, size, i + 3))
	{
		u8 c = p[i + 3];
		int head, body;
		if (m->codec == MXF_MPEG2)
		{
			head = c == 0xB3 || c == 0xB8 || c == 0x00;
			body = c >= 0x01 && c <= 0xAF;
		}
		else
		{
			head = (c & 31) == 9;
			body = (c & 31) == 1 || (c & 31) == 5;
		}
		if (head && seen)
		{
			size_t cut = i && !p[i - 1] && m->codec == MXF_AVC ? i - 1 : i;
			if (!add_piece(&m->pic, &m->npic, &m->cpic, at + from, cut - from))
				return MXF_ERR_MEMORY;
			from = cut;
			seen = 0;
		}
		seen |= body;
	}
	if (seen && !add_piece(&m->pic, &m->npic, &m->cpic, at + from, size - from))
		return MXF_ERR_MEMORY;
	return MXF_OK;
}

/* The index gives, for each picture in the order they are shown, how far it
 * is stored. Used only if it places every picture once. */
static int times_from_index(Mxf *m, const Reader *r)
{
	size_t i;
	u8 *used;
	int ok = 1;
	if (r->noffset < m->npic || !m->npic)
		return 0;
	used = calloc(m->npic, 1);
	if (!used)
		return 0;
	for (i = 0; i < m->npic && ok; i++)
	{
		long long at = (long long)i + r->offset[i];
		ok = r->known[i] && at >= 0 && at < (long long)m->npic && !used[at];
		if (ok)
			used[at] = 1;
	}
	if (ok)
		for (i = 0; i < m->npic; i++)
			m->pic[(long long)i + r->offset[i]].shown = (long long)i;
	free(used);
	return ok;
}

/* MPEG-2 pictures are numbered from the last group header. */
static int times_from_mpeg2(Mxf *m)
{
	size_t i, base = 0;
	int any = 0;
	for (i = 0; i < m->npic; i++)
	{
		const u8 *p = m->data + m->pic[i].at;
		size_t n = m->pic[i].size, at;
		for (at = start_code(p, n, 0); at + 5 < n; at = start_code(p, n, at + 3))
		{
			if (p[at + 3] == 0xB8)
			{
				base = i;
				any = 1;
			}
			else if (p[at + 3] == 0)
			{
				u32 t = (u32)p[at + 4] << 2 | p[at + 5] >> 6;
				if (!any)
					return 0;
				m->pic[i].shown = (long long)(base + t);
				break;
			}
			else if (p[at + 3] <= 0xAF)
				break;
		}
	}
	/* the first group may have lost the pictures shown before its first one */
	for (i = 1, base = 0; i < m->npic; i++)
		if (m->pic[i].shown < m->pic[base].shown)
			base = i;
	if (any)
	{
		long long first = m->pic[base].shown;
		for (i = 0; i < m->npic; i++)
			m->pic[i].shown -= first;
	}
	return any;
}

static int load_pictures(Mxf *m, const Reader *r, const Track *t, size_t start)
{
	const Set *track, *d = describe(r, t->number, &track);
	const u8 *v;
	int err = MXF_OK, times;
	size_t i, frame = 0, together = 1;
	m->codec = recognise(m->data + t->first, t->first_size);
	if ((v = tag(d, 0x3203, 4)))
		m->width = rd32(v);
	if ((v = tag(d, 0x3202, 4)))
		m->height = rd32(v);
	/* the height of one field, when they are apart */
	if ((v = tag(d, 0x320C, 1)) && (*v == 1 || *v == 2))
		m->height *= 2;
	if (m->codec == MXF_AVC)
	{
		/* stored in whole blocks: 1088 lines for 1080 */
		const u8 *w = tag(d, 0x3209, 4), *h = tag(d, 0x3208, 4);
		u32 lines = h ? rd32(h) * (v && (*v == 1 || *v == 2) ? 2 : 1) : 0;
		if (w && rd32(w) && rd32(w) <= m->width)
			m->width = rd32(w);
		if (lines && lines <= m->height)
			m->height = lines;
	}
	if ((v = tag(d, 0x320E, 8)) && rd32(v) && rd32(v + 4))
	{
		m->aspect_num = rd32(v);
		m->aspect_den = rd32(v + 4);
	}
	if ((v = tag(track, 0x4B01, 8)) || (v = tag(d, 0x3001, 8)))
	{
		m->fps_num = rd32(v);
		m->fps_den = rd32(v + 4);
	}
	/* a clip-wrapped track may count in anything: no picture rate above this */
	if (!m->fps_num || !m->fps_den || m->fps_num / m->fps_den > 300)
	{
		m->fps_num = 25;
		m->fps_den = 1;
	}
	/* a description of colours (0x29), or of luminance and differences */
	m->colour = d && d->type == 0x29 ? MXF_RGB : MXF_YCC;
	if ((v = tag(d, 0x3401, 2)) && v[0] == 0xD8)
		m->colour = MXF_XYZ;
	/* the level of black: 0 when the whole range is used */
	if ((v = tag(d, 0x3304, 4)) || (v = tag(d, 0x3407, 4)))
		m->range = rd32(v) ? 1 : 2;
	picture_size(m, m->data + t->first, t->first_size);
	if ((v = tag(d, 0x321A, 16)) && v[8] == 4 && v[9] == 1 && v[10] == 1 && v[11] == 1 && v[12] == 2)
		m->matrix = v[13] == 1 ? 6 : v[13] == 2 ? 1 : v[13] == 6 ? 9 : 0;
	if (m->codec == MXF_OTHER)
		describe_raw(m, d, t->first_size, t->elements == 1);
	if (m->codec == MXF_DV || m->codec == MXF_DVCPRO)
	{
		u32 w, h;
		frame = dv_frame(m->data + t->first, t->first_size, &w, &h);
		/* pictures at 50 and 60 Hz may go by two */
		if (t->elements > 1 && t->first_size >= 2 * frame && t->first_size <= 8 * frame && m->fps_num < 0x10000000)
		{
			together = t->first_size / frame;
			m->fps_num *= (u32)together;
		}
	}
	else if (m->codec == MXF_RAW)
		frame = m->raw.size;
	if (m->codec > MXF_RAW)
		return MXF_OK;
	if (!m->width || !m->height || m->width > 16384 || m->height > 16384)
		return MXF_ERR_BITSTREAM;
	if (t->elements == 1)
		err = cut_pictures(m, r, t->first, t->first_size);
	else
	{
		const u8 *k, *p;
		size_t at = start, len;
		while (err == MXF_OK && (p = element(m->data, m->size, &at, &k, &len)))
			if (len && is_essence(k) && rd32(k + 12) == t->number)
				for (i = 0; i < together && err == MXF_OK; i++)
				{
					size_t from = i * frame;
					if (from < len && !add_piece(&m->pic, &m->npic, &m->cpic, (size_t)(p - m->data) + from, together > 1 && len - from > frame ? frame : len - from))
						err = MXF_ERR_MEMORY;
				}
	}
	if (err != MXF_OK)
		return err;
	/* a file cut short ends in the middle of a picture */
	while (frame && m->npic && m->pic[m->npic - 1].size < frame)
		m->npic--;
	if (m->codec == MXF_J2K)
		for (i = 0; i < m->npic; i++)
		{
			size_t skip = codestream(m->data + m->pic[i].at, m->pic[i].size);
			m->pic[i].at += skip;
			m->pic[i].size -= skip;
		}
	/* the index of H.264 files is not always filled in */
	times = (m->codec == MXF_AVC && times_from_avc(m)) ||
	        ((m->codec == MXF_MPEG2 || m->codec == MXF_AVC) && times_from_index(m, r)) ||
	        (m->codec == MXF_MPEG2 && times_from_mpeg2(m));
	if (!times)
		for (i = 0; i < m->npic; i++)
			m->pic[i].shown = (long long)i;
	for (i = 0; i < m->npic; i++)
		if (m->pic[i].shown != (long long)i)
			m->reordered = 1;
	return MXF_OK;
}

/* ------------------------------------------------------------------------- */
/* Sound                                                                     */
/* ------------------------------------------------------------------------- */

/* Fills s from the descriptor; a reason is returned when it is not read. */
static const char *describe_sound(const Reader *r, const Track *t, MxfSound *s)
{
	static const u8 pcm[4] = {0x04, 0x02, 0x02, 0x01};
	const Set *track, *d = describe(r, t->number, &track);
	const u8 *v = tag(d, 0x3D06, 16);
	memset(s, 0, sizeof(*s));
	s->number = t->number;
	if (!d)
		return "has no description";
	if (v && v[8] == 0x04 && memcmp(v + 8, pcm, 4))
		return "is compressed";
	s->big_endian = v && !memcmp(v + 8, pcm, 4) && v[12] == 0x7E;
	v = tag(d, 0x3D07, 4);
	s->channels = v && rd32(v) <= 64 ? (int)rd32(v) : 0;
	v = tag(d, 0x3D01, 4);
	s->bits = v && rd32(v) <= 32 ? (int)rd32(v) : 0;
	v = tag(d, 0x3D03, 8);
	s->rate = v && rd32(v + 4) ? rd32(v) / rd32(v + 4) : 0;
	if (!s->channels || s->rate < 4000 || s->rate > 768000)
		return "has no usable description";
	s->aes3 = (t->number >> 24) == 0x06 && (t->number >> 8 & 0xFF) == 0x10;
	if (s->aes3)
	{
		if (s->channels > 8)
			return "has more channels than D-10 allows";
		s->block = 32;
		return NULL;
	}
	if (s->bits != 16 && s->bits != 24 && s->bits != 32 && s->bits != 20 && s->bits != 8)
		return "has an unusual number of bits";
	v = tag(d, 0x3D0A, 2);
	s->block = v && rd16(v) ? rd16(v) : (size_t)s->channels * ((s->bits + 7) / 8);
	if (s->block % s->channels || s->block / s->channels < (size_t)(s->bits + 7) / 8 || s->block / s->channels > 4)
		s->block = (size_t)s->channels * ((s->bits + 7) / 8);
	return NULL;
}

static int load_sound(Mxf *m, const Reader *r, size_t start)
{
	int i, picked = 0, tracks = 0;
	for (i = 0; i < r->ntrack; i++)
	{
		const Track *t = &r->track[i];
		MxfSound s;
		const char *why;
		if (t->kind != 6 || !t->elements)
			continue;
		tracks++;
		why = describe_sound(r, t, &s);
		if (why)
		{
			if (!picked)
				m->skipped_sound = why;
			continue;
		}
		/* television puts each channel in its own track: the first two are
		 * the left and the right */
		if (!picked || (picked == 1 && !s.aes3 && s.channels == 1 && m->snd[0].channels == 1 && !m->snd[0].aes3 && s.rate == m->snd[0].rate))
			m->snd[picked++] = s;
	}
	m->nsnd = picked;
	m->more_sound = tracks - picked;
	if (!picked)
		return MXF_OK;
	m->skipped_sound = NULL;
	m->out_channels = picked == 2 || m->snd[0].channels > 1 ? 2 : 1;
	for (i = 0; i < picked; i++)
	{
		MxfSound *s = &m->snd[i];
		const u8 *k, *p;
		size_t at = start, len;
		while ((p = element(m->data, m->size, &at, &k, &len)))
		{
			size_t from = (size_t)(p - m->data);
			if (!is_essence(k) || rd32(k + 12) != s->number)
				continue;
			if (s->aes3)
			{
				/* a byte, the number of samples, the channels in use */
				size_t n = len >= 4 ? p[1] | (size_t)p[2] << 8 : 0;
				if (len < 4 + 32)
					continue;
				from += 4;
				len -= 4;
				if (n && n * 32 < len)
					len = n * 32;
			}
			len -= len % s->block;
			if (len && !add_piece(&s->seg, &s->nseg, &s->cseg, from, len))
				return MXF_ERR_MEMORY;
		}
	}
	return MXF_OK;
}

/* One channel of the sample at p, on 16 bits. */
static int value(const MxfSound *s, const u8 *p, int channel)
{
	size_t w;
	if (s->aes3)
	{
		p += 4 * channel;
		return (short)((u32)(p[1] >> 4) | (u32)p[2] << 4 | (u32)(p[3] & 15) << 12);
	}
	w = s->block / s->channels;
	p += w * channel;
	if (w == 1)
		return (p[0] - 128) * 256;
	return s->big_endian ? (short)(p[0] << 8 | p[1]) : (short)(p[w - 1] << 8 | p[w - 2]);
}

size_t mxf_read_sound(Mxf *m, short *out, size_t n)
{
	size_t done;
	int i;
	for (done = 0; done < n; done++)
	{
		int v[2] = {0, 0}, left = 0;
		for (i = 0; i < m->nsnd; i++)
		{
			MxfSound *s = &m->snd[i];
			const u8 *p;
			if (s->cur >= s->nseg)
				continue;
			left = 1;
			p = m->data + s->seg[s->cur].at + s->cur_at;
			if (m->nsnd == 2)
				v[i] = value(s, p, 0);
			else if ((s->channels == 6 || (m->cinema && s->channels > 6)) && !s->aes3)
			{
				/* left, right, centre, low, left and right behind: dialogue
				 * is in the centre. Halved, so as not to clip. */
				int c = value(s, p, 2) * 181 / 256;
				v[0] = (value(s, p, 0) + c + value(s, p, 4) * 181 / 256) * 106 / 256;
				v[1] = (value(s, p, 1) + c + value(s, p, 5) * 181 / 256) * 106 / 256;
			}
			else
			{
				v[0] = value(s, p, 0);
				v[1] = s->channels > 1 ? value(s, p, 1) : 0;
			}
			s->cur_at += s->block;
			if (s->cur_at >= s->seg[s->cur].size)
			{
				s->cur++;
				s->cur_at = 0;
			}
		}
		if (!left)
			break;
		*out++ = (short)v[0];
		if (m->out_channels == 2)
			*out++ = (short)v[1];
	}
	return done;
}

void mxf_seek_sound(Mxf *m, unsigned long long sample)
{
	int i;
	for (i = 0; i < m->nsnd; i++)
	{
		MxfSound *s = &m->snd[i];
		unsigned long long left = sample;
		for (s->cur = s->cur_at = 0; s->cur < s->nseg; s->cur++)
		{
			unsigned long long n = (s->seg[s->cur].size + s->block - 1) / s->block;
			if (left < n)
			{
				s->cur_at = (size_t)left * s->block;
				break;
			}
			left -= n;
		}
	}
}

/* ------------------------------------------------------------------------- */

void mxf_close(Mxf *m)
{
	free(m->pic);
	free(m->snd[0].seg);
	free(m->snd[1].seg);
	memset(m, 0, sizeof(*m));
}

int mxf_open(Mxf *m, const u8 *data, size_t size)
{
	Reader *r;
	long start, patience = 100000000;
	int i, err;
	const Track *pictures = NULL;
	memset(m, 0, sizeof(*m));
	m->data = data;
	m->size = size;
	start = mxf_find_start(data, size);
	if (start < 0)
		return MXF_ERR_BITSTREAM;
	r = calloc(1, sizeof(*r));
	if (!r)
		return MXF_ERR_MEMORY;
	r->patience = &patience;
	err = scan(r, data, size, (size_t)start);
	if (err == MXF_OK)
	{
		/* 5 pictures, 8 pictures and sound together (DV) */
		for (i = 0; i < r->ntrack && !pictures; i++)
			if ((r->track[i].kind == 5 || r->track[i].kind == 8) && r->track[i].elements)
				pictures = &r->track[i];
		if (pictures)
			err = load_pictures(m, r, pictures, (size_t)start);
		if (err == MXF_OK)
			err = load_sound(m, r, (size_t)start);
		if (err == MXF_OK && !m->codec && !m->nsnd && !m->skipped_sound)
			err = r->encrypted ? MXF_ERR_ENCRYPTED : MXF_ERR_EMPTY;
	}
	free(r->set);
	free(r->offset);
	free(r->known);
	free(r);
	if (err != MXF_OK)
		mxf_close(m);
	return err;
}
