/*
 *  What the two parts of the filter share: dmx_mxf.c reads one MXF file,
 *  dmx_package.c the lists of a package and the files they name.
 */
#ifndef DMX_MXF_H
#define DMX_MXF_H

#include <gpac/filters.h>
#include "mxf.h"

typedef struct PackagePlayer PackagePlayer;

typedef struct
{
	GF_FilterPid *ipid, *v_opid, *a_opid;
	Mxf mxf;
	Bool opened;
	size_t next;          /* the next picture */
	u32 delay;            /* pictures by which H.264 is presented late */
	u8 *config;           /* of H.264 */
	u32 config_size;
	u64 samples;
	Bool sound_done;
	PackagePlayer *package;   /* NULL for a file on its own */
} GF_MXFDmxCtx;

/* The output of the pictures, made or described again for those of this file. */
void mxfdmx_describe_video(GF_MXFDmxCtx *ctx, const Mxf *m);
GF_FilterPacket *mxfdmx_picture_packet(GF_MXFDmxCtx *ctx, const Mxf *m, const u8 *data, size_t size);
GF_Err mxfdmx_new_sound(GF_Filter *filter, GF_MXFDmxCtx *ctx, u32 rate, u32 channels);

GF_Err package_start(GF_Filter *filter, GF_MXFDmxCtx *ctx, const u8 *data, u32 size);
/* A file that the package has asked for. */
GF_Err package_configure_pid(GF_MXFDmxCtx *ctx, GF_FilterPid *pid, Bool is_remove);
GF_Err package_process(GF_Filter *filter, GF_MXFDmxCtx *ctx);
void package_stop(GF_MXFDmxCtx *ctx);

#endif
