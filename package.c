/*
 *  Packages of digital cinema and of programme masters: see package.h.
 *
 *  Only what is needed of XML: elements, their text, no attribute. Prefixes of
 *  names are ignored, as the same list is written with and without.
 */
#include "package.h"
#include <stdlib.h>
#include <string.h>

#define MAX_ITEMS 20000

typedef struct
{
	const char *p, *end;
	const char *name;      /* of the element, without its prefix */
	size_t len;
	int closing, empty;    /* </name>, <name/> */
	const char *text;      /* what follows, up to the next '<' */
	size_t textlen;
} Xml;

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *find(const char *p, const char *end, const char *what)
{
	size_t n = strlen(what);
	for (; (size_t)(end - p) >= n; p++)
		if (*p == *what && !memcmp(p, what, n))
			return p;
	return NULL;
}

/* The next element, opened or closed; 0 at the end. */
static int next(Xml *x)
{
	while ((x->p = x->p < x->end ? memchr(x->p, '<', (size_t)(x->end - x->p)) : NULL))
	{
		const char *p = ++x->p, *q;
		if (p >= x->end)
			break;
		if (*p == '!' || *p == '?')
		{
			const char *stop = (x->end - p > 3 && !memcmp(p, "!--", 3)) ? "-->" : *p == '?' ? "?>" : ">";
			x->p = find(p, x->end, stop);
			if (!x->p)
				return 0;
			continue;
		}
		x->closing = *p == '/';
		p += x->closing;
		x->name = p;
		for (; p < x->end && *p != '>' && *p != '/' && !is_space(*p); p++)
			if (*p == ':')
				x->name = p + 1;
		x->len = (size_t)(p - x->name);
		/* a value of attribute may hold a '>' */
		for (q = NULL; p < x->end && (q || *p != '>'); p++)
		{
			if (q ? *p == *q : (*p == '"' || *p == '\''))
				q = q ? NULL : p;
		}
		if (p >= x->end)
			break;
		x->empty = p[-1] == '/';
		x->text = ++p;
		q = p < x->end ? memchr(p, '<', (size_t)(x->end - p)) : NULL;
		x->p = q ? q : x->end;
		x->textlen = (size_t)(x->p - p);
		while (x->textlen && is_space(*x->text))
			x->text++, x->textlen--;
		while (x->textlen && is_space(x->text[x->textlen - 1]))
			x->textlen--;
		return 1;
	}
	x->p = x->end;
	return 0;
}

static int is(const Xml *x, const char *name)
{
	return x->len == strlen(name) && !memcmp(x->name, name, x->len);
}

static int opens(const Xml *x, const char *name)
{
	return !x->closing && !x->empty && is(x, name);
}

static int closes(const Xml *x, const char *name)
{
	return x->closing && is(x, name);
}

/* urn:uuid:, then 36 characters whose letters may be large or small. */
static void read_id(const Xml *x, char *id)
{
	const char *s = x->text;
	size_t n = x->textlen, i;
	for (i = n; i > 0; i--)
		if (s[i - 1] == ':')
			break;
	s += i;
	n -= i;
	id[0] = 0;
	if (n != PKG_ID - 1)
		return;
	for (i = 0; i < n; i++)
		id[i] = (char)(s[i] >= 'A' && s[i] <= 'Z' ? s[i] + 32 : s[i]);
	id[n] = 0;
}

static unsigned long long number(const char **s, const char *end)
{
	unsigned long long v = 0;
	while (*s < end && (is_space(**s) || **s == '/'))
		++*s;
	for (; *s < end && **s >= '0' && **s <= '9'; ++*s)
		v = v < 1000000000000ULL ? v * 10 + (unsigned)(**s - '0') : v;
	return v;
}

static unsigned long long read_number(const Xml *x)
{
	const char *s = x->text;
	return number(&s, x->text + x->textlen);
}

static void read_rate(const Xml *x, unsigned int *num, unsigned int *den)
{
	const char *s = x->text, *end = x->text + x->textlen;
	unsigned long long n = number(&s, end), d = number(&s, end);
	if (n && n <= 1000000 && d <= 1000000)
	{
		*num = (unsigned)n;
		*den = d ? (unsigned)d : 1;
	}
}

/* The path of a file, relative to the asset map. NULL if it leads elsewhere. */
static char *read_path(const Xml *x)
{
	const char *s = x->text, *end = s + x->textlen;
	char *path, *o;
	if (x->textlen > 7 && !memcmp(s, "file://", 7))
		s += 7;
	while (s < end && *s == '/')
		s++;
	if (s >= end || find(s, end, "://"))
		return NULL;
	o = path = malloc((size_t)(end - s) * 3 + 1);
	if (!path)
		return NULL;
	while (s < end)
	{
		static const char *const hex = "0123456789ABCDEF";
		char c = *s++;
		if (c == '&' && end - s >= 4 && !memcmp(s, "amp;", 4))
			s += 4;
		else if (c == '&' && end - s >= 5 && !memcmp(s, "apos;", 5))
			c = '\'', s += 5;
		if (c == '\\')
			c = '/';
		if (c <= ' ' || c == '#' || c == '?' || c == '%' || c == ':' || c == '"' || c == 127)
		{
			/* already written for an address */
			if (c == '%' && end - s >= 2 && strchr("0123456789abcdefABCDEF", s[0]) && strchr("0123456789abcdefABCDEF", s[1]))
			{
				*o++ = c;
				continue;
			}
			*o++ = '%';
			*o++ = hex[(unsigned char)c >> 4];
			*o++ = hex[(unsigned char)c & 15];
		}
		else
			*o++ = c;
	}
	*o = 0;
	return path;
}

static int grow(void **list, size_t n, size_t each)
{
	void *q;
	if (n % 64)
		return 1;
	if (n >= MAX_ITEMS || !(q = realloc(*list, (n + 64) * each)))
		return 0;
	*list = q;
	return 1;
}

PkgKind pkg_kind(const char *xml, size_t size)
{
	Xml x = {0};
	x.p = xml;
	x.end = xml + size;
	if (!size || !next(&x) || x.closing)
		return PKG_UNKNOWN;
	return is(&x, "AssetMap") ? PKG_ASSET_MAP : is(&x, "CompositionPlaylist") ? PKG_PLAYLIST : PKG_UNKNOWN;
}

int pkg_read_asset_map(Package *p, const char *xml, size_t size)
{
	Xml x = {0};
	PkgAsset a = {{0}, NULL, 0};
	int in = 0;
	x.p = xml;
	x.end = xml + size;
	while (next(&x))
	{
		if (opens(&x, "Asset"))
		{
			free(a.path);
			memset(&a, 0, sizeof(a));
			in = 1;
		}
		else if (!in)
			continue;
		else if (opens(&x, "Id") && !a.id[0])
			read_id(&x, a.id);
		/* <PackingList>true</PackingList> or, in the first packages, <PackingList/> */
		else if (is(&x, "PackingList") && !x.closing)
			a.packing_list = x.empty || !(x.textlen == 5 && !memcmp(x.text, "false", 5));
		/* a file cut in several has more than one, and is not read */
		else if (opens(&x, "Path") && !a.path)
			a.path = read_path(&x);
		else if (closes(&x, "Asset"))
		{
			in = 0;
			if (!a.id[0] || !a.path)
				continue;
			if (!grow((void **)&p->asset, p->nasset, sizeof(a)))
			{
				free(a.path);
				return PKG_ERR_MEMORY;
			}
			p->asset[p->nasset++] = a;
			a.path = NULL;
		}
	}
	free(a.path);
	return p->nasset ? PKG_OK : PKG_ERR_XML;
}

int pkg_read_playlist(Package *p, const char *xml, size_t size)
{
	Xml x = {0};
	PkgClip c;
	enum { NOTHING, PICTURE, SOUND } what = NOTHING;
	int in = 0, imf = 0;               /* in a clip; the list is one of IMF */
	unsigned int rate_num = 24, rate_den = 1;
	unsigned long long intrinsic = 0, repeat = 1;
	int given = 0;                     /* a duration is written, that may be 0 */
	char track[PKG_ID] = "", sound_track[PKG_ID] = "", unused[PKG_ID];
	double base = 0, at[3] = {0, 0, 0};     /* of the reel; where each kind has got to */
	memset(&c, 0, sizeof(c));
	x.p = xml;
	x.end = xml + size;
	while (next(&x))
	{
		int done = 0;
		if (opens(&x, "Reel") || opens(&x, "Segment"))
			at[PICTURE] = at[SOUND] = base;
		else if (closes(&x, "Reel") || closes(&x, "Segment"))
		{
			/* the pictures say how long a reel is; sound alone does if there are none */
			base = at[PICTURE] > base ? at[PICTURE] : at[SOUND];
			what = NOTHING;
			in = 0;
		}
		else if (opens(&x, "MainPicture") || opens(&x, "MainStereoscopicPicture") || opens(&x, "MainSound"))
		{
			what = is(&x, "MainSound") ? SOUND : PICTURE;
			p->stereo3d |= is(&x, "MainStereoscopicPicture");
			in = 1;
		}
		else if (opens(&x, "MainImageSequence") || opens(&x, "MainAudioSequence"))
		{
			what = is(&x, "MainAudioSequence") ? SOUND : PICTURE;
			imf = 1;
			track[0] = 0;
		}
		else if (closes(&x, "MainImageSequence") || closes(&x, "MainAudioSequence"))
			what = NOTHING;
		else if (imf && what && !in && opens(&x, "TrackId"))
		{
			read_id(&x, track);
			/* one track of sound is played, the same in all the segments */
			if (what == SOUND)
			{
				if (!sound_track[0])
					memcpy(sound_track, track, sizeof(track));
				else if (strcmp(sound_track, track))
				{
					what = NOTHING;
					p->other_sound = 1;
				}
			}
		}
		else if (imf && what && opens(&x, "Resource"))
			in = 1;
		else if (!in)
		{
			/* that of the whole list, for the resources that give none */
			if (!what && opens(&x, "EditRate"))
				read_rate(&x, &rate_num, &rate_den);
			continue;
		}
		else if (!imf && opens(&x, "Id"))
			read_id(&x, c.id[0] ? unused : c.id);
		else if (imf && opens(&x, "TrackFileId"))
			read_id(&x, c.id);
		else if (opens(&x, "EditRate"))
			read_rate(&x, &c.rate_num, &c.rate_den);
		else if (opens(&x, "IntrinsicDuration"))
			intrinsic = read_number(&x);
		else if (opens(&x, "EntryPoint"))
			c.entry = read_number(&x);
		else if (opens(&x, "Duration") || opens(&x, "SourceDuration"))
			c.duration = read_number(&x), given = 1;
		else if (opens(&x, "RepeatCount"))
			repeat = read_number(&x);
		else if (opens(&x, "KeyId"))
			c.encrypted = 1;
		else if (closes(&x, "MainPicture") || closes(&x, "MainStereoscopicPicture") || closes(&x, "MainSound") || closes(&x, "Resource"))
			done = 1;
		if (opens(&x, "MainPicture") || opens(&x, "MainStereoscopicPicture") || opens(&x, "MainSound") || opens(&x, "Resource"))
		{
			memset(&c, 0, sizeof(c));
			intrinsic = 0;
			repeat = 1;
			given = 0;
		}
		if (!done)
			continue;
		in = 0;
		if (!c.rate_num)
			c.rate_num = rate_num, c.rate_den = rate_den;
		if (!given && intrinsic > c.entry)
			c.duration = intrinsic - c.entry;
		if (c.id[0] && c.duration && c.duration < 10000000000ULL)
		{
			PkgClip **list = what == SOUND ? &p->sound : &p->picture;
			size_t *n = what == SOUND ? &p->nsound : &p->npicture;
			while (repeat--)
			{
				if (!grow((void **)list, *n, sizeof(c)))
					return PKG_ERR_MEMORY;
				c.start = at[what];
				c.end = at[what] += (double)c.duration * c.rate_den / c.rate_num;
				(*list)[(*n)++] = c;
			}
		}
		if (!imf)
			what = NOTHING;
	}
	p->length = base;
	return p->npicture || p->nsound ? PKG_OK : PKG_ERR_XML;
}

const PkgAsset *pkg_find(const Package *p, const char *id)
{
	size_t i;
	for (i = 0; i < p->nasset; i++)
		if (!strcmp(p->asset[i].id, id))
			return &p->asset[i];
	return NULL;
}

void pkg_free(Package *p)
{
	size_t i;
	for (i = 0; i < p->nasset; i++)
		free(p->asset[i].path);
	free(p->asset);
	free(p->picture);
	free(p->sound);
	memset(p, 0, sizeof(*p));
}
