/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / MXF demultiplexer filter
 *
 *  MXF (SMPTE 377) is the container of television production and of digital
 *  cinema. mxf.c finds the pictures and the sound; this file hands them to the
 *  session: a video pid with its codec for the decoder to be found, and the
 *  sound as PCM, which needs none. The packages made of several such files are
 *  the matter of dmx_package.c.
 */

#include <emscripten/emscripten.h>
#include <gpac/filters.h>
#include <gpac/constants.h>
#include <gpac/mpeg4_odf.h>
#include <gpac/avparse.h>
#include <string.h>

#include "dmx_mxf.h"
#include "package.h"

static GF_Err mxfdmx_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_MXFDmxCtx *ctx = gf_filter_get_udta(filter);
	if (ctx->ipid && (pid != ctx->ipid))
		return ctx->package ? package_configure_pid(ctx, pid, is_remove) : is_remove ? GF_OK : GF_REQUIRES_NEW_INSTANCE;
	if (is_remove)
	{
		if (ctx->v_opid) gf_filter_pid_remove(ctx->v_opid);
		if (ctx->a_opid) gf_filter_pid_remove(ctx->a_opid);
		ctx->ipid = ctx->v_opid = ctx->a_opid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	ctx->ipid = pid;
	/* the whole file: its description may be at the end. The outputs are
	 * created once it is read. */
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	return GF_OK;
}

/* ------------------------------------------------------------------ H.264 */

/* The parameter sets found in the first pictures, as MP4 wants them. */
static GF_Err mxfdmx_avc_config(GF_MXFDmxCtx *ctx)
{
	GF_AVCConfig *cfg = gf_odf_avc_cfg_new();
	size_t i;
	GF_Err e;
	if (!cfg)
		return GF_OUT_OF_MEM;
	cfg->configurationVersion = 1;
	cfg->nal_unit_size = 4;
	for (i = 0; (i < ctx->mxf.npic) && (i < 2); i++)
	{
		const u8 *p = ctx->mxf.data + ctx->mxf.pic[i].at, *unit;
		size_t at = 0, len;
		while ((len = mxf_next_unit(p, ctx->mxf.pic[i].size, &at, &unit)))
		{
			u32 type = unit[0] & 31, k;
			GF_List *list = (type == 7) ? cfg->sequenceParameterSets : (type == 8) ? cfg->pictureParameterSets : NULL;
			GF_NALUFFParam *sl;
			if (!list || (len < 2) || (len > 65535) || (gf_list_count(list) >= 31))
				continue;
			for (k = 0; k < gf_list_count(list); k++)
			{
				sl = gf_list_get(list, k);
				if ((sl->size == len) && !memcmp(sl->data, unit, len))
					break;
			}
			if (k < gf_list_count(list))
				continue;
			GF_SAFEALLOC(sl, GF_NALUFFParam);
			if (!sl)
				break;
			sl->data = gf_malloc(len);
			if (!sl->data)
			{
				gf_free(sl);
				break;
			}
			memcpy(sl->data, unit, len);
			sl->size = (u16)len;
			gf_list_add(list, sl);
			if ((type == 7) && (len >= 4) && !cfg->AVCProfileIndication)
			{
				cfg->AVCProfileIndication = unit[1];
				cfg->profile_compatibility = unit[2];
				cfg->AVCLevelIndication = unit[3];
				/* what the samples are is only written for these profiles;
				 * GPAC would refuse zeros */
				cfg->chroma_format = ((unit[1] == 122) || (unit[1] == 244)) ? 2 : 1;
				cfg->luma_bit_depth = cfg->chroma_bit_depth = ((unit[1] == 110) || (unit[1] == 122)) ? 10 : 8;
			}
		}
	}
	if (!gf_list_count(cfg->sequenceParameterSets) || !gf_list_count(cfg->pictureParameterSets))
		e = GF_NON_COMPLIANT_BITSTREAM;
	else
		e = gf_odf_avc_cfg_write(cfg, &ctx->config, &ctx->config_size);
	gf_odf_avc_cfg_del(cfg);
	return e;
}

/* A parameter set that the configuration already has. */
static Bool mxfdmx_in_config(const GF_MXFDmxCtx *ctx, const u8 *unit, size_t len)
{
	size_t i;
	for (i = 0; i + len <= ctx->config_size; i++)
		if ((ctx->config[i] == unit[0]) && !memcmp(ctx->config + i, unit, len))
			return GF_TRUE;
	return GF_FALSE;
}

/* Units one after the other, each after its size: the form of H.264 in MP4. */
static GF_FilterPacket *mxfdmx_avc_packet(GF_MXFDmxCtx *ctx, const u8 *p, size_t size, Bool *is_key)
{
	const u8 *unit;
	u8 *out = NULL;
	size_t at, len, total = 0;
	GF_FilterPacket *pck = NULL;
	int pass;
	*is_key = GF_FALSE;
	for (pass = 0; pass < 2; pass++)
	{
		if (pass)
		{
			if (!total || (total > 0x7FFFFFFF))
				return NULL;
			pck = gf_filter_pck_new_alloc(ctx->v_opid, (u32)total, &out);
			if (!pck)
				return NULL;
		}
		at = 0;
		while ((len = mxf_next_unit(p, size, &at, &unit)))
		{
			u32 type = unit[0] & 31;
			/* delimiters and filling have no place in MP4 */
			if ((type == 9) || (type == 12) || (type == 10) || (type == 11))
				continue;
			if (((type == 7) || (type == 8)) && mxfdmx_in_config(ctx, unit, len))
				continue;
			if (type == 5)
				*is_key = GF_TRUE;
			if (pass)
			{
				out[0] = (u8)(len >> 24);
				out[1] = (u8)(len >> 16);
				out[2] = (u8)(len >> 8);
				out[3] = (u8)len;
				memcpy(out + 4, unit, len);
				out += len + 4;
			}
			else
				total += len + 4;
		}
	}
	return pck;
}

/* ---------------------------------------------------------------- outputs */

static u32 mxfdmx_codec(const Mxf *m)
{
	static const u32 prores[2] = {GF_CODECID_APCN, GF_CODECID_AP4H};
	switch (m->codec)
	{
	case MXF_MPEG2: return GF_CODECID_MPEG2_MAIN;
	case MXF_AVC: return GF_CODECID_AVC;
	case MXF_J2K: return GF_CODECID_J2K;
	case MXF_PRORES: return prores[(m->prores == 3) ? 1 : 0];
	case MXF_DV: return GF_4CC('d', 'v', 's', 'd');
	case MXF_DNXHD: return GF_CODECID_DNXHD;
	/* the frames say which one it is */
	case MXF_DVCPRO: return GF_4CC('d', 'v', '5', 'p');
	case MXF_RAW: return GF_CODECID_RAW;
	default: return 0;
	}
}

static GF_Err mxfdmx_new_video(GF_Filter *filter, GF_MXFDmxCtx *ctx)
{
	Mxf *m = &ctx->mxf;
	GF_Err e;
	if (m->codec == MXF_AVC)
	{
		size_t i;
		e = mxfdmx_avc_config(ctx);
		if (e)
			return e;
		/* a picture cannot be shown before it is decoded */
		for (i = 0; i < m->npic; i++)
			if ((m->pic[i].shown < (long long)i) && ((long long)i - m->pic[i].shown > ctx->delay))
				ctx->delay = (u32)(i - m->pic[i].shown);
	}
	ctx->v_opid = gf_filter_pid_new(filter);
	if (!ctx->v_opid)
		return GF_OUT_OF_MEM;
	mxfdmx_describe_video(ctx, m);
	return GF_OK;
}

/* What standard definition and the rest use, when the file does not say. */
static int mxfdmx_matrix(const Mxf *m)
{
	return m->matrix ? m->matrix : (m->height > 576) ? 1 : 6;
}

/* A picture that stands on its own, as its decoder wants it. */
GF_FilterPacket *mxfdmx_picture_packet(GF_MXFDmxCtx *ctx, const Mxf *m, const u8 *data, size_t size)
{
	GF_FilterPacket *pck;
	u8 *out;
	if (!size || (size >= 0x7FFFFFFF))
		return NULL;
	if (m->codec == MXF_RAW)
	{
		if (size < m->raw.size)
			return NULL;
		pck = gf_filter_pck_new_alloc(ctx->v_opid, (u32)((size_t)(m->width & ~1u) * (m->height & ~1u) * 3 / 2), &out);
		if (pck)
			raw_to_420(&m->raw, data, m->range != 1, mxfdmx_matrix(m), out);
		return pck;
	}
	pck = gf_filter_pck_new_alloc(ctx->v_opid, (u32)size, &out);
	if (pck)
		memcpy(out, data, size);
	return pck;
}

void mxfdmx_describe_video(GF_MXFDmxCtx *ctx, const Mxf *m)
{
	GF_FilterPid *pid = ctx->v_opid;
	gf_filter_pid_set_property(pid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(pid, GF_PROP_PID_CODECID, &PROP_UINT(mxfdmx_codec(m)));
	gf_filter_pid_set_property(pid, GF_PROP_PID_TIMESCALE, &PROP_UINT(m->fps_num));
	gf_filter_pid_set_property(pid, GF_PROP_PID_FPS, &PROP_FRAC_INT(m->fps_num, m->fps_den));
	gf_filter_pid_set_property(pid, GF_PROP_PID_WIDTH, &PROP_UINT((m->codec == MXF_RAW) ? m->width & ~1u : m->width));
	gf_filter_pid_set_property(pid, GF_PROP_PID_HEIGHT, &PROP_UINT((m->codec == MXF_RAW) ? m->height & ~1u : m->height));
	gf_filter_pid_set_property(pid, GF_PROP_PID_NB_FRAMES, &PROP_UINT((u32)m->npic));
	gf_filter_pid_set_property(pid, GF_PROP_PID_DURATION, &PROP_FRAC64_INT((s64)m->npic * m->fps_den, m->fps_num));
	if (m->aspect_num && m->aspect_den)
	{
		u64 num = (u64)m->aspect_num * m->height, den = (u64)m->aspect_den * m->width, a = num, b = den;
		while (b)
		{
			u64 t = a % b;
			a = b;
			b = t;
		}
		num /= a;
		den /= a;
		/* descriptions round 16:9, and some give nonsense */
		if ((num < 65536) && (den < 65536) && (num < den * 4) && (den < num * 4))
		{
			if (ABSDIFF(num * 100, den * 100) <= den)
				num = den = 1;
			gf_filter_pid_set_property(pid, GF_PROP_PID_SAR, &PROP_FRAC_INT((u32)num, (u32)den));
		}
	}
	if (ctx->config)
		gf_filter_pid_set_property(pid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA(ctx->config, ctx->config_size));
	if (ctx->delay)
		gf_filter_pid_set_property(pid, GF_PROP_PID_DELAY, &PROP_LONGSINT(-(s64)ctx->delay * m->fps_den));
	if ((m->codec == MXF_DNXHD) && m->range)
		gf_filter_pid_set_property(pid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL((m->range == 2) ? GF_TRUE : GF_FALSE));
	if (m->codec == MXF_RAW)
	{
		gf_filter_pid_set_property(pid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
		gf_filter_pid_set_property(pid, GF_PROP_PID_STRIDE, &PROP_UINT(m->width & ~1u));
		gf_filter_pid_set_property(pid, GF_PROP_PID_STRIDE_UV, &PROP_UINT(m->width / 2));
		gf_filter_pid_set_property(pid, GF_PROP_PID_COLR_MX, &PROP_UINT(mxfdmx_matrix(m)));
		gf_filter_pid_set_property(pid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL(((m->raw.kind < RAW_RGB) && (m->range == 2)) ? GF_TRUE : GF_FALSE));
	}
	if (m->codec == MXF_J2K)
	{
		/* the codestream does not say what its components are */
		Bool ycc = (m->colour == MXF_YCC) ? GF_TRUE : GF_FALSE;
		gf_filter_pid_set_property(pid, GF_PROP_PID_PIXFMT, &PROP_UINT(ycc ? GF_PIXEL_YUV : GF_PIXEL_RGB));
		if (ycc)
			gf_filter_pid_set_property(pid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL(GF_FALSE));
		if (m->colour == MXF_XYZ)
			gf_filter_pid_set_property(pid, GF_PROP_PID_COLR_PRIMARIES, &PROP_UINT(10));
	}
}

GF_Err mxfdmx_new_sound(GF_Filter *filter, GF_MXFDmxCtx *ctx, u32 rate, u32 channels)
{
	GF_FilterPid *pid = ctx->a_opid = gf_filter_pid_new(filter);
	if (!pid)
		return GF_OUT_OF_MEM;
	gf_filter_pid_set_property(pid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_AUDIO));
	gf_filter_pid_set_property(pid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(pid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(GF_AUDIO_FMT_S16));
	gf_filter_pid_set_property(pid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(rate));
	gf_filter_pid_set_property(pid, GF_PROP_PID_TIMESCALE, &PROP_UINT(rate));
	gf_filter_pid_set_property(pid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(channels));
	gf_filter_pid_set_property(pid, GF_PROP_PID_CHANNEL_LAYOUT, &PROP_LONGUINT((channels == 2)
		? (GF_AUDIO_CH_FRONT_LEFT | GF_AUDIO_CH_FRONT_RIGHT) : GF_AUDIO_CH_FRONT_CENTER));
	return GF_OK;
}

static GF_Err mxfdmx_open(GF_Filter *filter, GF_MXFDmxCtx *ctx, const u8 *data, u32 size)
{
	Mxf *m = &ctx->mxf;
	GF_Err e = GF_OK;
	switch (mxf_open(m, data, size))
	{
	case MXF_OK: break;
	case MXF_ERR_MEMORY: return GF_OUT_OF_MEM;
	case MXF_ERR_ENCRYPTED:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The file is encrypted\n"));
		return GF_NOT_SUPPORTED;
	case MXF_ERR_EMPTY:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] No picture and no sound in this file: they may be in others, that it refers to\n"));
		return GF_NOT_SUPPORTED;
	default:
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] Not an MXF file, or a damaged one\n"));
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	ctx->opened = GF_TRUE;
	if (m->npic)
		e = mxfdmx_new_video(filter, ctx);
	else if (m->codec)
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[MXFDmx] The pictures are in %s, which has no decoder here: they are ignored\n", mxf_codec_name(m->codec)));
	if (e)
		return e;
	if (m->nsnd)
		e = mxfdmx_new_sound(filter, ctx, m->snd[0].rate, m->out_channels);
	else if (m->skipped_sound)
		GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[MXFDmx] The sound %s: it is ignored\n", m->skipped_sound));
	if (m->more_sound && m->nsnd)
		GF_LOG(GF_LOG_INFO, GF_LOG_CONTAINER, ("[MXFDmx] %d more tracks of sound are ignored\n", m->more_sound));
	if (e)
		return e;
	return (ctx->v_opid || ctx->a_opid) ? GF_OK : GF_NOT_SUPPORTED;
}

/* ---------------------------------------------------------------- packets */

static GF_Err mxfdmx_send_picture(GF_MXFDmxCtx *ctx)
{
	Mxf *m = &ctx->mxf;
	const MxfPicture *p = &m->pic[ctx->next];
	const u8 *data = m->data + p->at;
	GF_FilterPacket *pck;
	Bool key = GF_TRUE;
	if (m->codec == MXF_AVC)
		pck = mxfdmx_avc_packet(ctx, data, p->size, &key);
	else
	{
		pck = mxfdmx_picture_packet(ctx, m, data, p->size);
		if (m->codec == MXF_MPEG2)
		{
			/* a sequence or a group begins */
			u32 i;
			key = GF_FALSE;
			for (i = 0; (i + 3 < p->size) && (i < 8) && !key; i++)
				key = (!data[i] && !data[i + 1] && (data[i + 2] == 1) && ((data[i + 3] == 0xB3) || (data[i + 3] == 0xB8))) ? GF_TRUE : GF_FALSE;
		}
	}
	if (pck)
	{
		/* H.264 may go to the output as it is, and must be decodable in time;
		 * the MPEG-2 decoder only wants to know when pictures are shown */
		gf_filter_pck_set_cts(pck, (u64)(p->shown + ctx->delay) * m->fps_den);
		if (m->codec == MXF_AVC)
			gf_filter_pck_set_dts(pck, (u64)ctx->next * m->fps_den);
		gf_filter_pck_set_duration(pck, m->fps_den);
		gf_filter_pck_set_sap(pck, key ? GF_FILTER_SAP_1 : GF_FILTER_SAP_NONE);
		gf_filter_pck_set_framing(pck, GF_TRUE, GF_TRUE);
		gf_filter_pck_send(pck);
	}
	ctx->next++;
	return GF_OK;
}

static void mxfdmx_send_sound(GF_MXFDmxCtx *ctx)
{
	Mxf *m = &ctx->mxf;
	GF_FilterPacket *pck;
	u8 *out;
	size_t n;
	u32 want = 1024;
	pck = gf_filter_pck_new_alloc(ctx->a_opid, want * 2 * m->out_channels, &out);
	if (!pck)
	{
		ctx->sound_done = GF_TRUE;
		return;
	}
	n = mxf_read_sound(m, (short *)out, want);
	if (n < want)
		ctx->sound_done = GF_TRUE;
	if (!n)
	{
		gf_filter_pck_discard(pck);
		return;
	}
	gf_filter_pck_truncate(pck, (u32)n * 2 * m->out_channels);
	gf_filter_pck_set_cts(pck, ctx->samples);
	gf_filter_pck_set_dts(pck, ctx->samples);
	gf_filter_pck_set_duration(pck, (u32)n);
	gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1);
	gf_filter_pck_set_framing(pck, GF_TRUE, GF_TRUE);
	gf_filter_pck_send(pck);
	ctx->samples += n;
}

static GF_Err mxfdmx_process(GF_Filter *filter)
{
	GF_MXFDmxCtx *ctx = gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	Mxf *m = &ctx->mxf;
	const u8 *data;
	u32 size;

	if (!ctx->ipid)
		return GF_OK;
	if (ctx->package)
		return package_process(filter, ctx);
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			if (ctx->v_opid) gf_filter_pid_set_eos(ctx->v_opid);
			if (ctx->a_opid) gf_filter_pid_set_eos(ctx->a_opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (!ctx->opened && data && pkg_kind((const char *)data, size))
	{
		GF_Err e = package_start(filter, ctx, data, size);
		gf_filter_pid_drop_packet(ctx->ipid);
		if (e)
		{
			gf_filter_setup_failure(filter, e);
			return e;
		}
		return package_process(filter, ctx);
	}
	if (!ctx->opened)
	{
		GF_Err e = data ? mxfdmx_open(filter, ctx, data, size) : GF_IO_ERR;
		if (e)
		{
			mxf_close(m);
			gf_filter_pid_drop_packet(ctx->ipid);
			gf_filter_setup_failure(filter, e);
			return e;
		}
	}
	/* the packet is kept until its last picture is sent */
	m->data = data;

	/* the sound goes along with the pictures */
	for (;;)
	{
		Bool more_v = (ctx->v_opid && (ctx->next < m->npic)) ? GF_TRUE : GF_FALSE;
		Bool more_a = (ctx->a_opid && !ctx->sound_done) ? GF_TRUE : GF_FALSE;
		if (!more_v && !more_a)
			break;
		if ((!more_v || gf_filter_pid_would_block(ctx->v_opid)) && (!more_a || gf_filter_pid_would_block(ctx->a_opid)))
			return GF_OK;
		if (more_a && (!more_v || (ctx->samples * m->fps_num <= (u64)ctx->next * m->fps_den * m->snd[0].rate)))
			mxfdmx_send_sound(ctx);
		else
			mxfdmx_send_picture(ctx);
	}
	gf_filter_pid_drop_packet(ctx->ipid);
	if (ctx->v_opid) gf_filter_pid_set_eos(ctx->v_opid);
	if (ctx->a_opid) gf_filter_pid_set_eos(ctx->a_opid);
	return GF_EOS;
}

static void mxfdmx_finalize(GF_Filter *filter)
{
	GF_MXFDmxCtx *ctx = gf_filter_get_udta(filter);
	package_stop(ctx);
	mxf_close(&ctx->mxf);
	if (ctx->config)
		gf_free(ctx->config);
}

static GF_Err mxfdmx_initialize(GF_Filter *filter)
{
	/* the files of a package */
	gf_filter_set_max_extra_input_pids(filter, 3);
	return GF_OK;
}

static const char *mxfdmx_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	/* the lists of a package: other files are in XML, and those of the first
	 * packages have no extension */
	if (pkg_kind((const char *)data, size))
	{
		*score = GF_FPROBE_SUPPORTED;
		return "application/x-smpte-package+xml";
	}
	if (mxf_find_start(data, size) < 0)
		return NULL;
	*score = GF_FPROBE_SUPPORTED;
	return "application/mxf";
}

static const GF_FilterCapability MXFDmxCaps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
	CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "mxf"),
	CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "application/mxf|video/mxf|application/x-smpte-package+xml"),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
};

GF_FilterRegister MXFDmxRegister = {
	.name = "mxfdmx",
	GF_FS_SET_DESCRIPTION("MXF demultiplexer")
	GF_FS_SET_HELP("This filter demultiplexes MXF files, the container of television production and of digital cinema: MPEG-2, H.264, JPEG 2000, ProRes, DNxHD, DV and uncompressed pictures, and PCM sound. It also plays the packages of digital cinema (DCP) and of programme masters (IMF), from their asset map or a composition playlist.")
	.private_size = sizeof(GF_MXFDmxCtx),
	SETCAPS(MXFDmxCaps),
	.initialize = mxfdmx_initialize,
	.configure_pid = mxfdmx_configure_pid,
	.process = mxfdmx_process,
	.finalize = mxfdmx_finalize,
	.probe_data = mxfdmx_probe_data,
	.hint_class_type = GF_FS_CLASS_DEMULTIPLEXER
};

const GF_FilterRegister * EMSCRIPTEN_KEEPALIVE mxfdmx_register(GF_FilterSession *session)
{
	return &MXFDmxRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_mxfdmx(void) {
    gf_filter_auto_register("mxfdmx", mxfdmx_register);
}
