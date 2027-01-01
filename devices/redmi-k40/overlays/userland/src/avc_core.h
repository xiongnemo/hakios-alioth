/* SPDX-License-Identifier: MIT
 * H.264 from openh264 (tools/mk-openh264.sh), as Apple's file writers want it: every NAL behind its length instead of a start
 * code, the parameter sets apart, in an avcC record. Nothing of iOS in here: devices/redmi-k40/tools/test-avc.c runs it on the PC. */
#ifndef AVC_CORE_H
#define AVC_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "codec_api.h"

struct avc_settings {
	int     width, height;
	double  fps;                    /* expected, 0: 30 */
	int64_t bitrate;                /* 0: by size and rate */
	int     key_frames;             /* a picture that stands alone at the latest after so many (0: by key_seconds alone) */
	double  key_seconds;            /* ... and after so long (0: by key_frames alone) */
	bool    full_range, baseline;
	int     threads;
};
/* A picture of two planes as it lies, luma at the encoder's hand, chroma in pairs. */
struct avc_picture {
	const uint8_t *y, *cbcr;
	size_t  y_stride, cbcr_stride;
};
struct avc_coded {
	const uint8_t *data;            /* the encoder's until the next picture */
	size_t  bytes;
	bool    key, dropped;
};
struct avc {
	ISVCEncoder *encoder;
	struct avc_settings as;
	uint8_t *chroma;                /* openh264 takes three planes: the pairs are split into here */
	uint8_t *coded;
	size_t  coded_room;
	uint8_t sps[256], pps[128];     /* with their NAL header byte */
	size_t  sps_bytes, pps_bytes;
	uint64_t pictures, split_bytes;
	double  last_key;
};

static inline int64_t
avc_default_bitrate(int width, int height, double fps)
{
	double bits = (double)width * height * (fps > 0 ? fps : 30) * 0.10;

	return bits < 500000 ? 500000 : bits > 50000000 ? 50000000 : (int64_t)bits;
}

static void
avc_split(const uint8_t *pairs, size_t stride, uint8_t *cb, uint8_t *cr, size_t width, size_t height)
{
	for (size_t y = 0; y < height; y++, pairs += stride, cb += width, cr += width) {
		size_t x = 0;
#ifdef __aarch64__
		for (; x + 16 <= width; x += 16) {
			uint8x16x2_t two = vld2q_u8(pairs + 2 * x);

			vst1q_u8(cb + x, two.val[0]);
			vst1q_u8(cr + x, two.val[1]);
		}
#endif
		for (; x < width; x++) {
			cb[x] = pairs[2 * x];
			cr[x] = pairs[2 * x + 1];
		}
	}
}

static void
avc_close(struct avc *a)
{
	if (a->encoder != NULL) {
		(*a->encoder)->Uninitialize(a->encoder);
		WelsDestroySVCEncoder(a->encoder);
	}
	free(a->chroma);
	free(a->coded);
	memset(a, 0, sizeof(*a));
}

/* 0, or openh264's reason, -1 for a size it cannot have, -2 without memory. Nothing is left behind a failure. */
static int
avc_open(struct avc *a, const struct avc_settings *as)
{
	SEncParamExt p;
	SSpatialLayerConfig *l = &p.sSpatialLayers[0];
	int trace = WELS_LOG_ERROR, format = videoFormatI420, why;

	memset(a, 0, sizeof(*a));
	if (as->width < 16 || as->height < 16 || as->width > 4096 || as->height > 4096 || ((as->width | as->height) & 1) != 0) return -1;
	a->as = *as;
	if (!(a->as.fps >= 1 && a->as.fps <= 240)) a->as.fps = 30;
	if (a->as.bitrate < 10000) a->as.bitrate = avc_default_bitrate(as->width, as->height, a->as.fps);
	if (a->as.bitrate > 200000000) a->as.bitrate = 200000000;
	a->chroma = malloc((size_t)as->width * (size_t)as->height / 2);
	if (a->chroma == NULL || WelsCreateSVCEncoder(&a->encoder) != 0 || a->encoder == NULL) {
		a->encoder = NULL;
		avc_close(a);
		return -2;
	}
	(*a->encoder)->SetOption(a->encoder, ENCODER_OPTION_TRACE_LEVEL, &trace);
	(*a->encoder)->GetDefaultParams(a->encoder, &p);
	p.iUsageType = CAMERA_VIDEO_REAL_TIME;
	p.iPicWidth = as->width;
	p.iPicHeight = as->height;
	p.iTargetBitrate = (int)a->as.bitrate;
	p.iMaxBitrate = UNSPECIFIED_BIT_RATE;
	p.iRCMode = RC_BITRATE_MODE;
	p.fMaxFrameRate = (float)a->as.fps;
	p.iTemporalLayerNum = 1;
	p.iSpatialLayerNum = 1;
	p.iComplexityMode = LOW_COMPLEXITY;
	p.uiIntraPeriod = (unsigned)(as->key_frames > 0 ? as->key_frames : 0);
	p.iNumRefFrame = 1;
	p.eSpsPpsIdStrategy = CONSTANT_ID;      /* one pair for the whole file */
	p.bPrefixNalAddingCtrl = false;
	p.bEnableFrameSkip = false;             /* a file has a place for every picture */
	p.iEntropyCodingModeFlag = as->baseline ? 0 : 1;
	p.iMultipleThreadIdc = (unsigned short)(as->threads > 0 ? as->threads : 1);
	p.bUseLoadBalancing = as->threads > 1;
	p.bEnableSceneChangeDetect = true;
	p.bEnableAdaptiveQuant = false;
	p.bEnableBackgroundDetection = true;
	l->iVideoWidth = as->width;
	l->iVideoHeight = as->height;
	l->fFrameRate = p.fMaxFrameRate;
	l->iSpatialBitrate = p.iTargetBitrate;
	l->iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
	l->uiProfileIdc = as->baseline ? PRO_BASELINE : PRO_HIGH;
	l->uiLevelIdc = LEVEL_UNKNOWN;
	l->sSliceArgument.uiSliceMode = as->threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
	l->sSliceArgument.uiSliceNum = (unsigned)(as->threads > 1 ? as->threads : 1);
	l->bVideoSignalTypePresent = true;
	l->uiVideoFormat = VF_UNDEF;
	l->bFullRange = as->full_range;
	l->bColorDescriptionPresent = true;
	l->uiColorPrimaries = CP_BT709;
	l->uiTransferCharacteristics = TRC_BT709;
	l->uiColorMatrix = CM_BT709;
	why = (*a->encoder)->InitializeExt(a->encoder, &p);
	if (why == 0) why = (*a->encoder)->SetOption(a->encoder, ENCODER_OPTION_DATAFORMAT, &format);
	if (why != 0) {
		WelsDestroySVCEncoder(a->encoder);
		a->encoder = NULL;
		avc_close(a);
		return why;
	}
	return 0;
}

static int
avc_set_bitrate(struct avc *a, int64_t bitrate)
{
	SBitrateInfo b = { SPATIAL_LAYER_ALL, bitrate < 10000 ? 10000 : bitrate > 200000000 ? 200000000 : (int)bitrate };
	int why = (*a->encoder)->SetOption(a->encoder, ENCODER_OPTION_BITRATE, &b);

	if (why == 0) a->as.bitrate = b.iBitrate;
	return why;
}

static bool
avc_room(struct avc *a, size_t more)
{
	size_t room = a->coded_room;
	uint8_t *p;

	while (room < more) room = room != 0 ? room * 2 : 256 * 1024;
	if (room == a->coded_room) return true;
	if ((p = realloc(a->coded, room)) == NULL) return false;
	a->coded = p;
	a->coded_room = room;
	return true;
}

/* One picture, at `seconds' of its stream. 0 and *out, or what went wrong. */
static int
avc_encode(struct avc *a, const struct avc_picture *from, double seconds, bool key, struct avc_coded *out)
{
	const size_t w = (size_t)a->as.width, h = (size_t)a->as.height;
	SSourcePicture s;
	SFrameBSInfo info;
	size_t used = 0;
	int why;

	memset(out, 0, sizeof(*out));
	if (from->y == NULL || from->cbcr == NULL || from->y_stride < w || from->cbcr_stride < w) return -1;
	avc_split(from->cbcr, from->cbcr_stride, a->chroma, a->chroma + w * h / 4, w / 2, h / 2);
	a->split_bytes += w * h / 2;
	memset(&s, 0, sizeof(s));
	memset(&info, 0, sizeof(info));
	s.iColorFormat = videoFormatI420;
	s.iPicWidth = (int)w;
	s.iPicHeight = (int)h;
	s.iStride[0] = (int)from->y_stride;
	s.iStride[1] = s.iStride[2] = (int)(w / 2);
	s.pData[0] = (unsigned char *)(uintptr_t)from->y;       /* read only, in place */
	s.pData[1] = a->chroma;
	s.pData[2] = a->chroma + w * h / 4;
	s.uiTimeStamp = (long long)(seconds * 1000);
	if (key || (a->pictures != 0 && a->as.key_seconds > 0 && seconds - a->last_key >= a->as.key_seconds)) {
		(*a->encoder)->ForceIntraFrame(a->encoder, true);
	}
	why = (*a->encoder)->EncodeFrame(a->encoder, &s, &info);
	if (why != 0) return why;
	if (info.eFrameType == videoFrameTypeSkip || info.eFrameType == videoFrameTypeInvalid) {
		out->dropped = true;
		return 0;
	}
	for (int i = 0; i < info.iLayerNum; i++) {
		const SLayerBSInfo *l = &info.sLayerInfo[i];
		const uint8_t *at = l->pBsBuf;

		for (int n = 0; n < l->iNalCount; at += l->pNalLengthInByte[n], n++) {
			const size_t whole = (size_t)l->pNalLengthInByte[n];
			const size_t code = whole > 4 && at[0] == 0 && at[1] == 0 && at[2] == 0 && at[3] == 1 ? 4 :
			    whole > 3 && at[0] == 0 && at[1] == 0 && at[2] == 1 ? 3 : 0;
			const uint8_t *nal = at + code;
			const size_t bytes = whole - code;

			if (code == 0) return -3;
			switch (nal[0] & 31) {
			case 7:
				if (bytes > sizeof(a->sps)) return -4;
				memcpy(a->sps, nal, a->sps_bytes = bytes);
				continue;
			case 8:
				if (bytes > sizeof(a->pps)) return -4;
				memcpy(a->pps, nal, a->pps_bytes = bytes);
				continue;
			case 5:
				out->key = true;
				break;
			}
			if (!avc_room(a, used + 4 + bytes)) return -2;
			a->coded[used] = (uint8_t)(bytes >> 24);
			a->coded[used + 1] = (uint8_t)(bytes >> 16);
			a->coded[used + 2] = (uint8_t)(bytes >> 8);
			a->coded[used + 3] = (uint8_t)bytes;
			memcpy(a->coded + used + 4, nal, bytes);
			used += 4 + bytes;
		}
	}
	if (used == 0) return -3;
	if (out->key) a->last_key = seconds;
	a->pictures++;
	out->data = a->coded;
	out->bytes = used;
	return 0;
}

/* ISO/IEC 14496-15's AVCDecoderConfigurationRecord of the stream's two parameter sets. The bytes used, 0: none yet, or no room. */
static size_t
avc_record(const struct avc *a, uint8_t *to, size_t room)
{
	const bool high = a->sps_bytes > 3 && (a->sps[1] == 100 || a->sps[1] == 110 || a->sps[1] == 122 || a->sps[1] == 144);
	const size_t need = 6 + 2 + a->sps_bytes + 1 + 2 + a->pps_bytes + (high ? 4 : 0);
	size_t n = 0;

	if (a->sps_bytes < 4 || a->pps_bytes == 0 || room < need) return 0;
	to[n++] = 1;
	to[n++] = a->sps[1];
	to[n++] = a->sps[2];
	to[n++] = a->sps[3];
	to[n++] = 0xfc | 3;             /* lengths of four bytes */
	to[n++] = 0xe0 | 1;
	to[n++] = (uint8_t)(a->sps_bytes >> 8);
	to[n++] = (uint8_t)a->sps_bytes;
	memcpy(to + n, a->sps, a->sps_bytes);
	n += a->sps_bytes;
	to[n++] = 1;
	to[n++] = (uint8_t)(a->pps_bytes >> 8);
	to[n++] = (uint8_t)a->pps_bytes;
	memcpy(to + n, a->pps, a->pps_bytes);
	n += a->pps_bytes;
	if (high) {
		to[n++] = 0xfc | 1;     /* 4:2:0, */
		to[n++] = 0xf8;         /* eight bits a sample, twice */
		to[n++] = 0xf8;
		to[n++] = 0;            /* and no extensions of the SPS */
	}
	return n;
}
#endif