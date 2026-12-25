/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / MXF demultiplexer filter
 *
 *  Packages of digital cinema and of programme masters. The filter is given one
 *  of their lists, the asset map or a composition playlist; it asks the session
 *  for the other one, then for the MXF files, each when its turn comes, and
 *  plays the parts of them that the composition uses as one programme.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include "dmx_mxf.h"
#include "package.h"

typedef struct
{
	char id[PKG_ID];
	GF_Filter *src;
	GF_FilterPid *pid;
	GF_FilterPacket *pck;
	Mxf mxf;
	Bool opened, failed;
} Source;

struct PackagePlayer
{
	GF_Filter *filter;
	Package p;
	char *url;               /* of the first list: the others are next to it */
	enum { FIND_MAP, FIND_PLAYLIST, PREPARE, PLAY } stage;
	Source list, picture, sound;
	Source *waiting;         /* the one asked for: they come one at a time */
	size_t tried;            /* asset maps, then playlists */
	size_t v, a;             /* the current part of each kind */
	u64 v_in;                /* pictures sent of that part */
	Bool a_in;               /* the sound has been brought to its beginning */
	u32 timescale, rate;
	u64 a_end;
	Bool v_shown;            /* a picture has been sent */
	struct { MxfCodec codec; u32 w, h; MxfColour colour; } last;
};

/* --------------------------------------------------------------- sources */

static Bool package_on_failure(GF_Filter *failed, void *udta, GF_Err err)
{
	PackagePlayer *k = udta;
	if (err && k && k->waiting && (k->waiting->src == failed))
	{
		const PkgAsset *asset = pkg_find(&k->p, k->waiting->id);
		if (asset && (k->waiting != &k->list))
			GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] %s cannot be fetched: its part is played without it\n", asset->path));
		k->waiting->failed = GF_TRUE;
		k->waiting->src = NULL;
		k->waiting->pid = NULL;
		k->waiting = NULL;
		gf_filter_post_process_task(k->filter);
	}
	/* the message is ours: a file may be missing without harm */
	return GF_TRUE;
}

static void package_release(PackagePlayer *k, Source *s)
{
	mxf_close(&s->mxf);
	if (s->pck)
		gf_filter_pck_unref(s->pck);
	if (k->waiting == s)
		k->waiting = NULL;
	if (s->src)
	{
		GF_Filter *src = s->src;
		s->src = NULL;
		s->pid = NULL;
		gf_filter_remove_src(k->filter, src);
	}
	memset(s, 0, sizeof(*s));
}

static void package_ask(PackagePlayer *k, Source *s, const char *id, const char *path)
{
	GF_Err e = GF_OK;
	package_release(k, s);
	strcpy(s->id, id);
	k->waiting = s;
	s->src = gf_filter_connect_source(k->filter, path, k->url, GF_FALSE, &e);
	if (!s->src)
	{
		k->waiting = NULL;
		s->failed = GF_TRUE;
		return;
	}
	gf_filter_set_source(k->filter, s->src, NULL);
	gf_filter_set_setup_failure_callback(k->filter, s->src, package_on_failure, k);
}

GF_Err package_configure_pid(GF_MXFDmxCtx *ctx, GF_FilterPid *pid, Bool is_remove)
{
	PackagePlayer *k = ctx->package;
	GF_FilterEvent evt;
	if (is_remove)
	{
		Source *s = (k->list.pid == pid) ? &k->list : (k->picture.pid == pid) ? &k->picture : (k->sound.pid == pid) ? &k->sound : NULL;
		if (s)
			s->pid = NULL;
		return GF_OK;
	}
	if (!k->waiting || (k->waiting->pid && (k->waiting->pid != pid)))
		return GF_REQUIRES_NEW_INSTANCE;
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	if (k->waiting->pid)
		return GF_OK;
	k->waiting->pid = pid;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	gf_filter_pid_init_play_event(pid, &evt, 0, 1, "MXFDmx");
	gf_filter_pid_send_event(pid, &evt);
	return GF_OK;
}

/* The bytes of a source once they are all there. */
static const u8 *package_data(PackagePlayer *k, Source *s, u32 *size)
{
	GF_FilterPacket *pck;
	if (!s->pck && s->pid)
	{
		pck = gf_filter_pid_get_packet(s->pid);
		if (pck)
		{
			s->pck = pck;
			if (gf_filter_pck_ref(&s->pck))
				s->pck = NULL;
			gf_filter_pid_drop_packet(s->pid);
		}
		if (!s->pck && (pck || gf_filter_pid_is_eos(s->pid)))
			s->failed = GF_TRUE;
		if ((s->pck || s->failed) && (k->waiting == s))
			k->waiting = NULL;
	}
	return s->pck ? gf_filter_pck_get_data(s->pck, size) : NULL;
}

/* The MXF file of a part: GF_OK when it can be read, GF_NOT_READY while it is
 * coming, any other value when it will not be. */
static GF_Err package_open(PackagePlayer *k, Source *s, const PkgClip *c)
{
	const u8 *data;
	u32 size = 0;
	int res;
	if (strcmp(s->id, c->id))
	{
		const PkgAsset *asset;
		if (k->waiting)
			return GF_NOT_READY;
		asset = pkg_find(&k->p, c->id);
		if (!asset)
			GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The package has no file for %s, that its playlist uses\n", c->id));
		package_ask(k, s, c->id, asset ? asset->path : "");
		if (!asset)
			s->failed = GF_TRUE;
	}
	if (s->opened)
		return GF_OK;
	if (s->failed)
		return GF_URL_ERROR;
	data = package_data(k, s, &size);
	if (!data && !s->failed)
		return GF_NOT_READY;
	res = data ? mxf_open(&s->mxf, data, size) : MXF_ERR_EMPTY;
	if (res != MXF_OK)
	{
		const PkgAsset *asset = pkg_find(&k->p, c->id);
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] %s %s\n", asset ? asset->path : c->id, !data ? "cannot be fetched" : (res == MXF_ERR_ENCRYPTED) ? "is encrypted" : "cannot be read"));
		s->failed = GF_TRUE;
		return GF_URL_ERROR;
	}
	s->mxf.cinema = 1;
	s->opened = GF_TRUE;
	return GF_OK;
}

/* ----------------------------------------------------------------- lists */

/* GF_OK when both lists are read. */
static GF_Err package_lists(PackagePlayer *k)
{
	static const char *const maps[2] = {"ASSETMAP.xml", "ASSETMAP"};
	for (;;)
	{
		Source *s = &k->list;
		const u8 *data;
		u32 size = 0;
		int err;
		if (!s->id[0])
		{
			if (k->stage == FIND_MAP)
			{
				if (k->tried >= 2)
				{
					GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] No asset map next to the playlist, or none that can be fetched: only the full solvers read the files next to the first one\n"));
					return GF_URL_ERROR;
				}
				package_ask(k, s, "map", maps[k->tried++]);
			}
			else
			{
				/* the first playlist, among the lists of the package */
				const PkgAsset *asset = NULL;
				while ((k->tried < k->p.nasset) && !asset)
				{
					const PkgAsset *it = &k->p.asset[k->tried++];
					size_t n = strlen(it->path);
					if (!it->packing_list && (n > 4) && !stricmp(it->path + n - 4, ".xml"))
						asset = it;
				}
				if (!asset)
				{
					GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The package has no playlist, or none that can be fetched: only the full solvers read the files next to the first one\n"));
					return GF_NOT_SUPPORTED;
				}
				package_ask(k, s, asset->id, asset->path);
			}
		}
		data = package_data(k, s, &size);
		if (!data && !s->failed)
			return GF_NOT_READY;
		if (data && (pkg_kind((const char *)data, size) == ((k->stage == FIND_MAP) ? PKG_ASSET_MAP : PKG_PLAYLIST)))
		{
			err = (k->stage == FIND_MAP) ? pkg_read_asset_map(&k->p, (const char *)data, size) : pkg_read_playlist(&k->p, (const char *)data, size);
			package_release(k, s);
			if (err)
				return (err == PKG_ERR_MEMORY) ? GF_OUT_OF_MEM : GF_NON_COMPLIANT_BITSTREAM;
			return GF_OK;
		}
		package_release(k, s);
	}
}

/* The outputs, from the first part of each kind. Both are made at once: a
 * session that uses only one of them would stop before it knew the other. */
static GF_Err package_prepare(GF_MXFDmxCtx *ctx, PackagePlayer *k)
{
	Package *p = &k->p;
	GF_Err e = GF_OK, e_sound = GF_OK;
	if (p->stereo3d || (p->npicture && p->picture[0].encrypted) || (!p->npicture && p->sound[0].encrypted))
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The package is %s\n", p->stereo3d ? "in 3D: its pictures are not read" : "encrypted"));
		return GF_NOT_SUPPORTED;
	}
	if (p->npicture)
		e = package_open(k, &k->picture, &p->picture[0]);
	if (!e && p->nsound)
		e_sound = package_open(k, &k->sound, &p->sound[0]);
	if ((e == GF_NOT_READY) || (e_sound == GF_NOT_READY))
		return GF_NOT_READY;
	if (e || (e_sound && !p->npicture))
		return e ? e : e_sound;
	if (p->npicture)
	{
		Mxf *m = &k->picture.mxf;
		if (!m->npic || (m->codec == MXF_AVC) || (m->codec == MXF_MPEG2))
		{
			GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The pictures of the package are in %s, which is not read in a package\n", mxf_codec_name(m->codec)));
			return GF_NOT_SUPPORTED;
		}
		ctx->v_opid = gf_filter_pid_new(k->filter);
		if (!ctx->v_opid)
			return GF_OUT_OF_MEM;
		k->timescale = m->fps_num;
		mxfdmx_describe_video(ctx, m);
		k->last.codec = m->codec;
		k->last.w = m->width;
		k->last.h = m->height;
		k->last.colour = m->colour;
		gf_filter_pid_set_property(ctx->v_opid, GF_PROP_PID_NB_FRAMES, &PROP_UINT((u32)(p->picture[p->npicture - 1].end * m->fps_num / m->fps_den + 0.5)));
		gf_filter_pid_set_property(ctx->v_opid, GF_PROP_PID_DURATION, &PROP_FRAC64_INT((s64)(p->length * m->fps_num + 0.5), m->fps_num));
	}
	if (p->nsound)
	{
		/* silence where a file is missing */
		k->rate = (!e_sound && k->sound.mxf.nsnd) ? k->sound.mxf.snd[0].rate : 48000;
		k->a_end = (u64)((p->npicture ? p->length : p->sound[p->nsound - 1].end) * k->rate + 0.5);
		e = mxfdmx_new_sound(k->filter, ctx, k->rate, 2);
		if (e)
			return e;
		if (p->other_sound)
			GF_LOG(GF_LOG_INFO, GF_LOG_CONTAINER, ("[MXFDmx] The composition has other tracks of sound, that are ignored\n"));
	}
	return GF_OK;
}

/* --------------------------------------------------------------- packets */

/* One picture. GF_NOT_READY when its file is still coming. */
static GF_Err package_send_picture(GF_MXFDmxCtx *ctx, PackagePlayer *k)
{
	const PkgClip *c = &k->p.picture[k->v];
	const Mxf *m = &k->picture.mxf;
	const MxfPicture *pic;
	GF_FilterPacket *pck;
	u64 first, count;
	u8 *out;
	GF_Err e = package_open(k, &k->picture, c);
	if (e == GF_NOT_READY)
		return e;
	if (!e && (!m->npic || (m->codec == MXF_AVC) || (m->codec == MXF_MPEG2)))
		e = GF_NOT_SUPPORTED;
	/* the playlist may count otherwise than the file */
	first = e ? 0 : c->entry * c->rate_den * m->fps_num / ((u64)c->rate_num * m->fps_den);
	count = e ? 0 : (c->duration * c->rate_den * m->fps_num + (u64)c->rate_num * m->fps_den / 2) / ((u64)c->rate_num * m->fps_den);
	if ((k->v_in >= count) || (first + k->v_in >= m->npic))
	{
		k->v++;
		k->v_in = 0;
		return GF_OK;
	}
	pic = &m->pic[first + k->v_in];
	if (pic->size && (pic->size < 0x7FFFFFFF))
	{
		if ((k->last.codec != m->codec) || (k->last.w != m->width) || (k->last.h != m->height) || (k->last.colour != m->colour))
		{
			mxfdmx_describe_video(ctx, m);
			gf_filter_pid_set_property(ctx->v_opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(k->timescale));
			k->last.codec = m->codec;
			k->last.w = m->width;
			k->last.h = m->height;
			k->last.colour = m->colour;
		}
		pck = gf_filter_pck_new_alloc(ctx->v_opid, (u32)pic->size, &out);
		if (!pck)
			return GF_OUT_OF_MEM;
		memcpy(out, m->data + pic->at, pic->size);
		gf_filter_pck_set_cts(pck, (u64)((c->start + (Double)k->v_in * m->fps_den / m->fps_num) * k->timescale + 0.5));
		gf_filter_pck_set_duration(pck, (u32)((u64)m->fps_den * k->timescale / m->fps_num));
		gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1);
		gf_filter_pck_set_framing(pck, GF_TRUE, GF_TRUE);
		gf_filter_pck_send(pck);
	}
	k->v_in++;
	return GF_OK;
}

/* A piece of sound, or of silence where the composition has none. */
static GF_Err package_send_sound(GF_MXFDmxCtx *ctx, PackagePlayer *k)
{
	const Package *p = &k->p;
	GF_FilterPacket *pck;
	const PkgClip *c = NULL;
	Mxf *m = &k->sound.mxf;
	u64 from = k->a_end, to = k->a_end;
	u32 want = 1024, got = 0;
	Bool silent = GF_TRUE;
	s16 *out;
	u8 *data;

	while (k->a < p->nsound)
	{
		c = &p->sound[k->a];
		from = (u64)(c->start * k->rate + 0.5);
		to = (u64)(c->end * k->rate + 0.5);
		if (ctx->samples < to)
			break;
		c = NULL;
		k->a++;
		k->a_in = GF_FALSE;
	}
	if (c && (ctx->samples >= from))
	{
		GF_Err e = package_open(k, &k->sound, c);
		if (e == GF_NOT_READY)
			return e;
		if (!e && m->nsnd && (m->snd[0].rate == k->rate))
		{
			if (!k->a_in)
				mxf_seek_sound(m, (u64)((Double)c->entry * c->rate_den / c->rate_num * k->rate + 0.5) + ctx->samples - from);
			k->a_in = GF_TRUE;
			silent = GF_FALSE;
		}
		if (to - ctx->samples < want)
			want = (u32)(to - ctx->samples);
	}
	else if (c && (from - ctx->samples < want))
		want = (u32)(from - ctx->samples);
	if (k->a_end - ctx->samples < want)
		want = (u32)(k->a_end - ctx->samples);

	pck = gf_filter_pck_new_alloc(ctx->a_opid, want * 4, &data);
	if (!pck)
		return GF_OUT_OF_MEM;
	out = (s16 *)data;
	if (!silent)
	{
		got = (u32)mxf_read_sound(m, out, want);
		if (m->out_channels == 1)
		{
			u32 i;
			for (i = got; i-- > 0;)
				out[2 * i] = out[2 * i + 1] = out[i];
		}
	}
	memset(out + 2 * got, 0, (size_t)(want - got) * 4);
	gf_filter_pck_set_cts(pck, ctx->samples);
	gf_filter_pck_set_dts(pck, ctx->samples);
	gf_filter_pck_set_duration(pck, want);
	gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1);
	gf_filter_pck_set_framing(pck, GF_TRUE, GF_TRUE);
	gf_filter_pck_send(pck);
	ctx->samples += want;
	return GF_OK;
}

GF_Err package_process(GF_Filter *filter, GF_MXFDmxCtx *ctx)
{
	PackagePlayer *k = ctx->package;
	GF_Err e = GF_OK;
	while (!e && (k->stage != PLAY))
	{
		if (k->stage == PREPARE)
			e = package_prepare(ctx, k);
		else
			e = package_lists(k);
		if (e == GF_NOT_READY)
			return GF_OK;
		if (e)
		{
			gf_filter_setup_failure(filter, e);
			return e;
		}
		/* the first list was one of the two: the other is known now */
		k->stage = (k->stage == PREPARE) ? PLAY : PREPARE;
	}
	for (;;)
	{
		Bool more_v = (ctx->v_opid && (k->v < k->p.npicture)) ? GF_TRUE : GF_FALSE;
		Bool more_a = (ctx->a_opid && (ctx->samples < k->a_end)) ? GF_TRUE : GF_FALSE;
		Bool sound_first;
		if (!more_v && !more_a)
			break;
		if ((!more_v || gf_filter_pid_would_block(ctx->v_opid)) && (!more_a || gf_filter_pid_would_block(ctx->a_opid)))
			return GF_OK;
		sound_first = more_a;
		if (more_a && more_v)
		{
			const PkgClip *c = &k->p.picture[k->v];
			Double shown = c->start + (Double)k->v_in * c->rate_den / c->rate_num;
			sound_first = ((Double)ctx->samples / k->rate <= shown) ? GF_TRUE : GF_FALSE;
		}
		e = sound_first ? package_send_sound(ctx, k) : package_send_picture(ctx, k);
		if (e == GF_NOT_READY)
			return GF_OK;
		if (e)
			return e;
	}
	package_release(k, &k->picture);
	package_release(k, &k->sound);
	if (ctx->v_opid) gf_filter_pid_set_eos(ctx->v_opid);
	if (ctx->a_opid) gf_filter_pid_set_eos(ctx->a_opid);
	return GF_EOS;
}

GF_Err package_start(GF_Filter *filter, GF_MXFDmxCtx *ctx, const u8 *data, u32 size)
{
	PackagePlayer *k;
	const GF_PropertyValue *url;
	PkgKind kind = pkg_kind((const char *)data, size);
	int err;
	GF_SAFEALLOC(k, PackagePlayer);
	if (!k)
		return GF_OUT_OF_MEM;
	ctx->package = k;
	k->filter = filter;
	url = gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_URL);
	if (!url)
		url = gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_FILEPATH);
	k->url = gf_strdup((url && url->value.string) ? url->value.string : "");
	if (kind == PKG_ASSET_MAP)
		err = pkg_read_asset_map(&k->p, (const char *)data, size);
	else
		err = pkg_read_playlist(&k->p, (const char *)data, size);
	k->stage = (kind == PKG_ASSET_MAP) ? FIND_PLAYLIST : FIND_MAP;
	return err ? ((err == PKG_ERR_MEMORY) ? GF_OUT_OF_MEM : GF_NON_COMPLIANT_BITSTREAM) : GF_OK;
}

void package_stop(GF_MXFDmxCtx *ctx)
{
	PackagePlayer *k = ctx->package;
	Source *s[3];
	u32 i;
	if (!k)
		return;
	/* the session is closing: the sources go by themselves */
	s[0] = &k->list;
	s[1] = &k->picture;
	s[2] = &k->sound;
	for (i = 0; i < 3; i++)
	{
		mxf_close(&s[i]->mxf);
		if (s[i]->pck)
			gf_filter_pck_unref(s[i]->pck);
	}
	pkg_free(&k->p);
	if (k->url)
		gf_free(k->url);
	gf_free(k);
	ctx->package = NULL;
}
