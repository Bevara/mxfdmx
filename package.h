/*
 *  Packages of digital cinema (DCP, SMPTE 429 and Interop) and of programme
 *  masters (IMF, SMPTE 2067): folders of MXF files, each with pictures or with
 *  sound only, and lists in XML that say how to play them. The asset map gives
 *  the file of each identifier; the composition playlist gives which part of
 *  which asset comes when.
 *
 *  C library only, so that it can be tried without GPAC.
 */
#ifndef PACKAGE_H
#define PACKAGE_H

#include <stddef.h>

#define PKG_ID 37          /* a UUID and its final zero */

typedef enum { PKG_UNKNOWN = 0, PKG_ASSET_MAP, PKG_PLAYLIST } PkgKind;

typedef struct
{
	char id[PKG_ID];
	char *path;            /* as in the address of a page: spaces are %20 */
	int packing_list;
} PkgAsset;

/* A part of an asset, from one time to another of the composition. */
typedef struct
{
	char id[PKG_ID];
	unsigned int rate_num, rate_den;       /* what the numbers below count */
	unsigned long long entry, duration;
	double start, end;                     /* in seconds */
	int encrypted;
} PkgClip;

typedef struct
{
	PkgAsset *asset;
	size_t nasset;
	PkgClip *picture, *sound;
	size_t npicture, nsound;
	double length;                         /* in seconds */
	int stereo3d;                          /* pictures for each eye */
	int other_sound;                       /* sound tracks left aside */
} Package;

#define PKG_OK          0
#define PKG_ERR_MEMORY -1
#define PKG_ERR_XML    -2

PkgKind pkg_kind(const char *xml, size_t size);
int pkg_read_asset_map(Package *p, const char *xml, size_t size);
int pkg_read_playlist(Package *p, const char *xml, size_t size);
const PkgAsset *pkg_find(const Package *p, const char *id);
void pkg_free(Package *p);

#endif
