//------------------------------------------------------------------------------
// Small picojpeg-compatible baseline JPEG decoder for MintAMP artwork.
//
// This file implements the public picojpeg entrypoints used by the Amiga GUI:
// pjpeg_decode_init() parses an in-memory JPEG supplied by the callback and
// pjpeg_decode_mcu() returns one decoded MCU at a time in the picojpeg MCU
// buffers.  It supports baseline sequential 8-bit grayscale and YCbCr JPEGs
// using H1V1, H2V1, H1V2, and H2V2 sampling, which matches the artwork path.
//------------------------------------------------------------------------------
#include "picojpeg.h"

#include <stdlib.h>
#include <string.h>
#include <stdlib.h>  /* MintVID: was miniamp_memguard.h (memguard macros unused) */

#define PJPG_MAX_COMPONENTS 4
#define PJPG_MAX_TABLES 4
#define PJPG_IN_CHUNK 128
#define PJPG_MARKER_NONE 0
#define PJ_LOOK_BITS 9

typedef signed short pj_i16;
typedef unsigned short pj_u16;
typedef unsigned char pj_u8;

typedef struct {
	pj_u8 valid;
	pj_u8 built;    /* MintVID: complete, from this picture or an earlier one */
	pj_u8 bits[16];
	pj_u8 vals[256];
	pj_u16 firstCode[16];
	pj_u16 firstSym[16];
	pj_u16 numVals;
	/* MintVID: codes of up to PJ_LOOK_BITS bits, as length << 8 | symbol. 0 =
	 * a longer code. */
	pj_u16 look[1 << PJ_LOOK_BITS];
} PjHuffTable;

typedef struct {
	pj_u8 id;
	pj_u8 h;
	pj_u8 v;
	pj_u8 tq;
	pj_u8 td;
	pj_u8 ta;
	pj_i16 dc;
} PjComponent;


static const pj_u8 gZigZag[64] = {
	0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
	12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
	35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
	58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};

#define PJ_IDCT_CONST_BITS 8
#define PJ_IDCT_PASS1_BITS 2
#define PJ_AAN_SCALE_BITS 14
#define PJ_AAN_QUANT_BITS (PJ_AAN_SCALE_BITS - PJ_IDCT_PASS1_BITS)

static const int gAANScale[64] = {
	16384, 22725, 21407, 19266, 16384, 12873,  8867,  4520,
	22725, 31521, 29692, 26722, 22725, 17855, 12299,  6270,
	21407, 29692, 27969, 25172, 21407, 16819, 11585,  5906,
	19266, 26722, 25172, 22654, 19266, 15137, 10426,  5315,
	16384, 22725, 21407, 19266, 16384, 12873,  8867,  4520,
	12873, 17855, 16819, 15137, 12873, 10114,  6967,  3552,
	 8867, 12299, 11585, 10426,  8867,  6967,  4799,  2446,
	 4520,  6270,  5906,  5315,  4520,  3552,  2446,  1247
};

static const int gIdctFix1082 = 277;
static const int gIdctFix1414 = 362;
static const int gIdctFix1848 = 473;
static const int gIdctFix2613 = 669;

static const pj_u8 *gJpegData;
static pj_u8 *gJpegOwned;   /* MintVID: the copy to free, if it is ours */
static unsigned long gJpegSize;
static unsigned long gPos;
static unsigned long gScanPos;
/* MintVID: the next gBitsLeft bits of the scan, left-aligned. Album artwork
 * could afford a function call per bit, 25 pictures a second cannot. */
static unsigned int gBitBuf;
static int gBitsLeft;
static int gMarker;
static int gWidth;
static int gHeight;
static int gNumComps;
static int gMaxH;
static int gMaxV;
static int gMcuW;
static int gMcuH;
static int gMcuPerRow;
static int gMcuPerCol;
static int gMcuIndex;
static int gRestartInterval;
static int gRestartLeft;
static int gNextRestart;
static int gReduce;
/* Adobe APP14 colour-transform flag: -1 none, 0 = CMYK (unchanged), 1 = YCbCr,
 * 2 = YCCK.  Only consulted for 4-component images to pick the CMYK vs YCCK
 * conversion; 3-component JPEGs stay plain YCbCr as before. */
static int gAppTransform;
static PjComponent gComp[PJPG_MAX_COMPONENTS];
static int gQuant[PJPG_MAX_TABLES][64];
static pj_u8 gQuantValid[PJPG_MAX_TABLES];
static PjHuffTable gHuff[2][PJPG_MAX_TABLES];
static pj_u8 gMCUBufR[256];
static pj_u8 gMCUBufG[256];
static pj_u8 gMCUBufB[256];

static int pj_read_byte(void)
{
	if (gPos >= gJpegSize)
		return -1;
	return gJpegData[gPos++];
}

static int pj_read_be16(void)
{
	int a = pj_read_byte();
	int b = pj_read_byte();
	if (a < 0 || b < 0)
		return -1;
	return (a << 8) | b;
}

static int pj_skip(unsigned long n)
{
	if (n > gJpegSize - gPos)
		return -1;
	gPos += n;
	return 0;
}

static int pj_next_marker(void)
{
	int c;
	do {
		c = pj_read_byte();
		if (c < 0)
			return -1;
	} while (c != 0xFF);
	do {
		c = pj_read_byte();
		if (c < 0)
			return -1;
	} while (c == 0xFF);
	while (c == 0) {
		do {
			c = pj_read_byte();
			if (c < 0)
				return -1;
		} while (c != 0xFF);
		do {
			c = pj_read_byte();
			if (c < 0)
				return -1;
		} while (c == 0xFF);
	}
	return c;
}

static int pj_read_entropy_byte(void)
{
	int c;
	if (gScanPos >= gJpegSize)
		return -1;
	c = gJpegData[gScanPos++];
	if (c == 0xFF) {
		int n;
		do {
			if (gScanPos >= gJpegSize)
				return -1;
			n = gJpegData[gScanPos++];
		} while (n == 0xFF);
		if (n != 0) {
			gMarker = n;
			return -1;
		}
	}
	return c;
}

/* Top up to at least 25 bits, or to the end of the scan or next marker. */
static void pj_fill_bits(void)
{
	const pj_u8 *data = gJpegData;
	unsigned long pos = gScanPos;
	while (gBitsLeft <= 24 && pos < gJpegSize && !gMarker) {
		int c = data[pos];
		if (c == 0xFF) {
			gScanPos = pos;
			c = pj_read_entropy_byte();
			pos = gScanPos;
			if (c < 0)
				break;
		} else
			pos++;
		gBitBuf |= (unsigned int)c << (24 - gBitsLeft);
		gBitsLeft += 8;
	}
	gScanPos = pos;
}

static int pj_get_bits(int n)
{
	int v;
	if (!n)
		return 0;
	if (gBitsLeft < n) {
		pj_fill_bits();
		if (gBitsLeft < n)
			return -1;
	}
	v = (int)(gBitBuf >> (32 - n));
	gBitBuf <<= n;
	gBitsLeft -= n;
	return v;
}

static int pj_extend(int v, int t)
{
	int vt;
	if (!t)
		return 0;
	vt = 1 << (t - 1);
	if (v < vt)
		v += -(1 << t) + 1;   /* MintVID: was (-1<<t); same value, no UB warning */
	return v;
}

static unsigned char pj_build_huff(PjHuffTable *ht)
{
	int i;
	int code = 0;
	int sym = 0;
	for (i = 0; i < 16; i++) {
		ht->firstCode[i] = (pj_u16)code;
		ht->firstSym[i] = (pj_u16)sym;
		sym += ht->bits[i];
		code = (code + ht->bits[i]) << 1;
		if (code > 0x1FFFF)
			return PJPG_BAD_DHT_COUNTS;
	}
	ht->numVals = (pj_u16)sym;
	memset(ht->look, 0, sizeof(ht->look));
	for (i = 0; i < PJ_LOOK_BITS; i++) {
		int n;
		int span = 1 << (PJ_LOOK_BITS - 1 - i);
		for (n = 0; n < ht->bits[i]; n++) {
			int at = (ht->firstCode[i] + n) * span;
			int k;
			pj_u16 entry = (pj_u16)((i + 1) << 8 | ht->vals[ht->firstSym[i] + n]);
			/* A malformed table can overflow its code space. The first
			 * match wins, as in the bit-by-bit search. */
			for (k = at; k < at + span && k < (1 << PJ_LOOK_BITS); k++)
				if (!ht->look[k])
					ht->look[k] = entry;
		}
	}
	ht->valid = 1;
	ht->built = 1;
	return 0;
}

static int pj_huff_decode(const PjHuffTable *ht)
{
	int len;
	int entry;
	if (gBitsLeft < 16)
		pj_fill_bits();
	entry = ht->look[gBitBuf >> (32 - PJ_LOOK_BITS)];
	if (entry) {
		len = entry >> 8;
		if (len > gBitsLeft)
			return -1;
		gBitBuf <<= len;
		gBitsLeft -= len;
		return entry & 0xFF;
	}
	for (len = PJ_LOOK_BITS + 1; len <= 16 && len <= gBitsLeft; len++) {
		int code = (int)(gBitBuf >> (32 - len));
		int count = ht->bits[len - 1];
		int first = ht->firstCode[len - 1];
		if (count && code >= first && code < first + count) {
			int idx = ht->firstSym[len - 1] + code - first;
			if (idx < 0 || idx >= ht->numVals)
				return -1;
			gBitBuf <<= len;
			gBitsLeft -= len;
			return ht->vals[idx];
		}
	}
	return -1;
}

static unsigned char pj_read_dqt(void)
{
	int len = pj_read_be16();
	if (len < 2)
		return PJPG_BAD_DQT_MARKER;
	len -= 2;
	while (len > 0) {
		int pqtq = pj_read_byte();
		int prec;
		int tq;
		int i;
		if (pqtq < 0)
			return PJPG_BAD_DQT_MARKER;
		prec = pqtq >> 4;
		tq = pqtq & 15;
		if (tq >= PJPG_MAX_TABLES)
			return PJPG_BAD_DQT_TABLE;
		if (len < 1 + 64 * (prec ? 2 : 1))
			return PJPG_BAD_DQT_LENGTH;
		for (i = 0; i < 64; i++) {
			int idx = gZigZag[i];
			int v = prec ? pj_read_be16() : pj_read_byte();
			int scaled;

			if (v < 0)
				return PJPG_BAD_DQT_MARKER;
			scaled = (int)(((long)v * gAANScale[idx] +
				(1L << (PJ_AAN_QUANT_BITS - 1))) >> PJ_AAN_QUANT_BITS);
			gQuant[tq][idx] = (scaled || !v) ? scaled : 1;
		}
		gQuantValid[tq] = 1;
		len -= 1 + 64 * (prec ? 2 : 1);
	}
	return len == 0 ? 0 : PJPG_BAD_DQT_LENGTH;
}

static unsigned char pj_read_dht(void)
{
	int len = pj_read_be16();
	if (len < 2)
		return PJPG_BAD_DHT_MARKER;
	len -= 2;
	while (len > 0) {
		int tc_th = pj_read_byte();
		int tc;
		int th;
		int i;
		int count = 0;
		const pj_u8 *spec;
		PjHuffTable *ht;
		if (tc_th < 0)
			return PJPG_BAD_DHT_MARKER;
		tc = tc_th >> 4;
		th = tc_th & 15;
		if (tc > 1 || th >= PJPG_MAX_TABLES)
			return PJPG_BAD_DHT_INDEX;
		ht = &gHuff[tc][th];
		ht->valid = 0;
		if (len < 17)
			return PJPG_BAD_DHT_MARKER;
		/* MintVID: Motion JPEG repeats its tables in every picture, and
		 * building them costs more than comparing them. */
		spec = gJpegData + gPos;
		if (ht->built && gJpegSize - gPos >= 16u + ht->numVals &&
			len >= 17 + ht->numVals &&
			!memcmp(spec, ht->bits, 16) &&
			!memcmp(spec + 16, ht->vals, ht->numVals)) {
			ht->valid = 1;
			gPos += 16u + ht->numVals;
			len -= 17 + ht->numVals;
			continue;
		}
		memset(ht, 0, sizeof(*ht));
		for (i = 0; i < 16; i++) {
			int b = pj_read_byte();
			if (b < 0)
				return PJPG_BAD_DHT_MARKER;
			ht->bits[i] = (pj_u8)b;
			count += b;
		}
		if (count > (tc ? 255 : 16) || len < 17 + count)
			return PJPG_BAD_DHT_COUNTS;
		for (i = 0; i < count; i++) {
			int v = pj_read_byte();
			if (v < 0)
				return PJPG_BAD_DHT_MARKER;
			ht->vals[i] = (pj_u8)v;
		}
		len -= 17 + count;
		if (pj_build_huff(ht))
			return PJPG_BAD_DHT_COUNTS;
	}
	return len == 0 ? 0 : PJPG_BAD_DHT_MARKER;
}

static unsigned char pj_read_sof0(void)
{
	int len = pj_read_be16();
	int precision;
	int i;
	if (len < 8)
		return PJPG_BAD_SOF_LENGTH;
	precision = pj_read_byte();
	gHeight = pj_read_be16();
	gWidth = pj_read_be16();
	gNumComps = pj_read_byte();
	if (precision != 8)
		return PJPG_BAD_PRECISION;
	if (gWidth <= 0)
		return PJPG_BAD_WIDTH;
	if (gHeight <= 0)
		return PJPG_BAD_HEIGHT;
	if (gNumComps != 1 && gNumComps != 3 && gNumComps != 4)
		return PJPG_UNSUPPORTED_COLORSPACE;
	if (len != 8 + 3 * gNumComps)
		return PJPG_BAD_SOF_LENGTH;
	gMaxH = 1;
	gMaxV = 1;
	for (i = 0; i < gNumComps; i++) {
		int hv;
		gComp[i].id = (pj_u8)pj_read_byte();
		hv = pj_read_byte();
		gComp[i].h = (pj_u8)(hv >> 4);
		gComp[i].v = (pj_u8)(hv & 15);
		gComp[i].tq = (pj_u8)pj_read_byte();
		gComp[i].dc = 0;
		if (!gComp[i].h || !gComp[i].v || gComp[i].tq >= PJPG_MAX_TABLES)
			return PJPG_UNSUPPORTED_SAMP_FACTORS;
		if (gComp[i].h > gMaxH)
			gMaxH = gComp[i].h;
		if (gComp[i].v > gMaxV)
			gMaxV = gComp[i].v;
	}
	if (gNumComps == 1) {
		if (gComp[0].h != 1 || gComp[0].v != 1)
			return PJPG_UNSUPPORTED_SAMP_FACTORS;
	} else if (gNumComps == 4) {
		/* CMYK/YCCK: only the simple, unsubsampled case (every component
		 * 1x1, one 8x8 block each) is handled -- this keeps the MCU decode a
		 * flat 4-block loop and covers the print-quality CMYK JPEGs that
		 * appear as album art.  Subsampled 4-component images are rejected. */
		if (gComp[0].h != 1 || gComp[0].v != 1 ||
			gComp[1].h != 1 || gComp[1].v != 1 ||
			gComp[2].h != 1 || gComp[2].v != 1 ||
			gComp[3].h != 1 || gComp[3].v != 1)
			return PJPG_UNSUPPORTED_SAMP_FACTORS;
	} else {
		if (gComp[1].h != 1 || gComp[1].v != 1 ||
			gComp[2].h != 1 || gComp[2].v != 1)
			return PJPG_UNSUPPORTED_SAMP_FACTORS;
		if (!((gComp[0].h == 1 && gComp[0].v == 1) ||
			(gComp[0].h == 2 && gComp[0].v == 1) ||
			(gComp[0].h == 1 && gComp[0].v == 2) ||
			(gComp[0].h == 2 && gComp[0].v == 2)))
			return PJPG_UNSUPPORTED_SAMP_FACTORS;
	}
	gMcuW = gMaxH * 8;
	gMcuH = gMaxV * 8;
	gMcuPerRow = (gWidth + gMcuW - 1) / gMcuW;
	gMcuPerCol = (gHeight + gMcuH - 1) / gMcuH;
	return 0;
}

static int pj_find_comp(int id)
{
	int i;
	for (i = 0; i < gNumComps; i++)
		if (gComp[i].id == id)
			return i;
	return -1;
}

static unsigned char pj_read_sos(void)
{
	int len = pj_read_be16();
	int comps;
	int i;
	if (len < 6)
		return PJPG_BAD_SOS_LENGTH;
	comps = pj_read_byte();
	if (comps != gNumComps || len != 6 + 2 * comps)
		return PJPG_NOT_SINGLE_SCAN;
	for (i = 0; i < comps; i++) {
		int id = pj_read_byte();
		int tabs = pj_read_byte();
		int ci = pj_find_comp(id);
		if (ci < 0)
			return PJPG_BAD_SOS_COMP_ID;
		gComp[ci].td = (pj_u8)(tabs >> 4);
		gComp[ci].ta = (pj_u8)(tabs & 15);
		if (gComp[ci].td >= PJPG_MAX_TABLES || gComp[ci].ta >= PJPG_MAX_TABLES)
			return PJPG_UNDEFINED_HUFF_TABLE;
	}
	if (pj_read_byte() != 0 || pj_read_byte() != 63 || pj_read_byte() != 0)
		return PJPG_UNSUPPORTED_MODE;
	gScanPos = gPos;
	gBitBuf = 0;
	gBitsLeft = 0;
	gMarker = PJPG_MARKER_NONE;
	gRestartLeft = gRestartInterval;
	gNextRestart = 0;
	return 0;
}

static unsigned char pj_read_dri(void)
{
	int len = pj_read_be16();
	if (len != 4)
		return PJPG_BAD_DRI_LENGTH;
	gRestartInterval = pj_read_be16();
	if (gRestartInterval < 0)
		return PJPG_BAD_DRI_LENGTH;
	return 0;
}

/* Reads an APP14 marker, capturing the Adobe colour-transform flag when the
 * segment is an "Adobe" marker (needed to tell CMYK from YCCK on 4-component
 * images).  Non-Adobe APP14 segments are simply skipped. */
static unsigned char pj_read_app14(void)
{
	int len = pj_read_be16();
	if (len < 2)
		return PJPG_BAD_VARIABLE_MARKER;
	if (len >= 14) {
		pj_u8 sig[5];
		int i;
		for (i = 0; i < 5; i++)
			sig[i] = (pj_u8)pj_read_byte();
		if (sig[0] == 'A' && sig[1] == 'd' && sig[2] == 'o' &&
			sig[3] == 'b' && sig[4] == 'e') {
			if (pj_skip(6)) /* version(2) + flags0(2) + flags1(2) */
				return PJPG_BAD_VARIABLE_MARKER;
			gAppTransform = pj_read_byte();
			if (len > 14 && pj_skip((unsigned long)(len - 14)))
				return PJPG_BAD_VARIABLE_MARKER;
			return 0;
		}
		if (pj_skip((unsigned long)(len - 2 - 5)))
			return PJPG_BAD_VARIABLE_MARKER;
		return 0;
	}
	if (pj_skip((unsigned long)(len - 2)))
		return PJPG_BAD_VARIABLE_MARKER;
	return 0;
}

static int pj_idct_descale(int x, int n)
{
	/* n is 3 for reduced DC output and 5 for the final IDCT pass,
	 * so the rounding add is at most 16 and cannot overflow here. */
	return (x + (1 << (n - 1))) >> n;
}

static int pj_idct_multiply(int x, int c)
{
	/* The fixed-point constants are bounded by +/-gIdctFix2613 (669).
	 * AAN dequantisation keeps pass-1 inputs within the IDCT guard-bit
	 * budget, so x * c fits in a signed 32-bit int without overflow. */
	return (x * c) >> PJ_IDCT_CONST_BITS;
}

static pj_u8 pj_idct_clamp(int x)
{
	if (x < 0)
		return 0;
	if (x > 255)
		return 255;
	return (pj_u8)x;
}

/* MintVID: what the IDCT's result (before its final +128) becomes. Full range
 * is JPEG's own. The other two are the limited range of video, which the
 * YUV420P converters expect. The index wraps at +/-2048, far outside what a
 * sound picture produces, so a damaged one cannot read past the table. */
#define PJ_RANGE_SIZE 4096
enum { PJ_FULL, PJ_LUMA, PJ_CHROMA, PJ_RANGES };
static pj_u8 gRange[PJ_RANGES][PJ_RANGE_SIZE];
static int gRangeReady;

static void pj_range_init(void)
{
	int i;
	if (gRangeReady)
		return;
	for (i = 0; i < PJ_RANGE_SIZE; i++) {
		int v = pj_idct_clamp((i < PJ_RANGE_SIZE / 2 ? i :
			i - PJ_RANGE_SIZE) + 128);
		gRange[PJ_FULL][i] = (pj_u8)v;
		gRange[PJ_LUMA][i] = (pj_u8)(16 + (v * 219 + 127) / 255);
		gRange[PJ_CHROMA][i] = (pj_u8)((128 * 255 + (v - 128) * 224 +
			127) / 255);
	}
	gRangeReady = 1;
}

/* One 8-point AAN pass: inputs i0-i7 to e0-e3 (even half) and o4-o7 (odd).
 * Written once so that literal zeros for i4-i7 fold away. */
#define PJ_IDCT_1D(i0, i1, i2, i3, i4, i5, i6, i7) \
	do { \
		int t10 = (i0) + (i4), t11 = (i0) - (i4); \
		int t13 = (i2) + (i6); \
		int t12 = pj_idct_multiply((i2) - (i6), gIdctFix1414) - t13; \
		int z13 = (i5) + (i3), z10 = (i5) - (i3); \
		int z11 = (i1) + (i7), z12 = (i1) - (i7); \
		int z5 = pj_idct_multiply(z10 + z12, gIdctFix1848); \
		e0 = t10 + t13; e3 = t10 - t13; \
		e1 = t11 + t12; e2 = t11 - t12; \
		o7 = z11 + z13; \
		o6 = pj_idct_multiply(z10, -gIdctFix2613) + z5 - o7; \
		o5 = pj_idct_multiply(z11 - z13, gIdctFix1414) - o6; \
		o4 = pj_idct_multiply(z12, gIdctFix1082) - z5 + o5; \
	} while (0)

/* cols: bit n set when column n has a coefficient at all; ac: when it has one
 * below row 0. low_rows: none in rows 4-7. */
static void pj_idct_block(const int *coef, unsigned cols, unsigned ac,
	int low_rows, pj_u8 *out, int stride, const pj_u8 *range)
{
	int workspace[64];
	int ctr;
	int low_cols = !(cols & 0xF0);
	int e0, e1, e2, e3, o4, o5, o6, o7;
	const int *in = coef;
	int *ws = workspace;

	for (ctr = low_cols ? 4 : 8; ctr > 0; ctr--, in++, ws++, ac >>= 1) {
		if (!(ac & 1)) {
			int dcval = in[0];

			ws[0] = dcval;
			ws[8] = dcval;
			ws[16] = dcval;
			ws[24] = dcval;
			ws[32] = dcval;
			ws[40] = dcval;
			ws[48] = dcval;
			ws[56] = dcval;
			continue;
		}
		if (low_rows)
			PJ_IDCT_1D(in[0], in[8], in[16], in[24], 0, 0, 0, 0);
		else
			PJ_IDCT_1D(in[0], in[8], in[16], in[24],
				in[32], in[40], in[48], in[56]);
		ws[0] = e0 + o7;
		ws[56] = e0 - o7;
		ws[8] = e1 + o6;
		ws[48] = e1 - o6;
		ws[16] = e2 + o5;
		ws[40] = e2 - o5;
		ws[32] = e3 + o4;
		ws[24] = e3 - o4;
	}

	ws = workspace;
#define PJ_PUT(i, x) out[i] = range[((x) >> (PJ_IDCT_PASS1_BITS + 3)) & \
	(PJ_RANGE_SIZE - 1)]
	for (ctr = 0; ctr < 8; ctr++, ws += 8, out += stride) {
		/* The rounding term of all eight outputs. */
		int dc = ws[0] + (1 << (PJ_IDCT_PASS1_BITS + 2));

		if (low_cols)
			PJ_IDCT_1D(dc, ws[1], ws[2], ws[3], 0, 0, 0, 0);
		else
			PJ_IDCT_1D(dc, ws[1], ws[2], ws[3],
				ws[4], ws[5], ws[6], ws[7]);
		PJ_PUT(0, e0 + o7);
		PJ_PUT(7, e0 - o7);
		PJ_PUT(1, e1 + o6);
		PJ_PUT(6, e1 - o6);
		PJ_PUT(2, e2 + o5);
		PJ_PUT(5, e2 - o5);
		PJ_PUT(4, e3 + o4);
		PJ_PUT(3, e3 - o4);
	}
#undef PJ_PUT
}

static void pj_fill_block(pj_u8 *out, int stride, int v)
{
	int row;
	for (row = 0; row < 8; row++, out += stride)
		memset(out, v, 8);
}

static unsigned char pj_decode_block(int ci, pj_u8 *out, int stride,
	const pj_u8 *range)
{
	int coef[64];
	PjComponent *c = &gComp[ci];
	const PjHuffTable *ht = &gHuff[1][c->ta];
	const int *quant = gQuant[c->tq];
	unsigned cols = 1, ac = 0;
	int high_rows = 0;
	unsigned int buf;
	int left;
	int s;
	int diff;
	int dc;
	int k;
	if (!gQuantValid[c->tq] || !gHuff[0][c->td].valid || !ht->valid)
		return PJPG_UNDEFINED_HUFF_TABLE;
	s = pj_huff_decode(&gHuff[0][c->td]);
	if (s < 0 || s > 15)
		return PJPG_DECODE_ERROR;
	diff = pj_get_bits(s);
	if (diff < 0)
		return PJPG_DECODE_ERROR;
	c->dc = (pj_i16)(c->dc + pj_extend(diff, s));
	dc = c->dc * quant[0];

	/* The bit buffer stays in registers for the block's other 63. */
	buf = gBitBuf;
	left = gBitsLeft;
#define PJ_REFILL() \
	do { \
		gBitBuf = buf; gBitsLeft = left; \
		pj_fill_bits(); \
		buf = gBitBuf; left = gBitsLeft; \
	} while (0)
	for (k = 1; k < 64; k++) {
		int rs, r, z;
		if (left < 16)
			PJ_REFILL();
		rs = ht->look[buf >> (32 - PJ_LOOK_BITS)];
		if (rs) {
			int len = rs >> 8;
			if (len > left)
				return PJPG_DECODE_ERROR;
			buf <<= len;
			left -= len;
			rs &= 0xFF;
		} else {
			gBitBuf = buf;
			gBitsLeft = left;
			rs = pj_huff_decode(ht);
			if (rs < 0)
				return PJPG_DECODE_ERROR;
			buf = gBitBuf;
			left = gBitsLeft;
		}
		r = rs >> 4;
		s = rs & 15;
		if (s == 0) {
			if (r == 15) {
				k += 15;
				continue;
			}
			break;
		}
		k += r;
		if (k >= 64)
			return PJPG_DECODE_ERROR;
		if (left < s) {
			PJ_REFILL();
			if (left < s)
				return PJPG_DECODE_ERROR;
		}
		diff = (int)(buf >> (32 - s));
		buf <<= s;
		left -= s;
		if (gReduce)
			continue;
		if (diff < 1 << (s - 1))
			diff += 1 - (1 << s);
		if (!(ac | (cols & 0xFE)))
			memset(coef, 0, sizeof(coef));
		z = gZigZag[k];
		coef[z] = diff * quant[z];
		cols |= 1u << (z & 7);
		if (z >= 8)
			ac |= 1u << (z & 7);
		high_rows |= z & 32;
	}
#undef PJ_REFILL
	gBitBuf = buf;
	gBitsLeft = left;

	if (!(ac | (cols & 0xFE))) {
		/* Only the average: reduced output rounds it before the shift of
		 * 3 that its quantiser scale leaves, the IDCT's is 5. */
		int v = gReduce ? pj_idct_descale(dc, 3) :
			pj_idct_descale(dc, PJ_IDCT_PASS1_BITS + 3);
		pj_fill_block(out, stride, range[v & (PJ_RANGE_SIZE - 1)]);
	} else {
		coef[0] = dc;
		pj_idct_block(coef, cols, ac, !high_rows, out, stride, range);
	}
	return 0;
}

static int pj_clamp(int x)
{
	if (x < 0)
		return 0;
	if (x > 255)
		return 255;
	return x;
}

static void pj_ycbcr_to_rgb(int y, int cb, int cr, pj_u8 *r, pj_u8 *g, pj_u8 *b)
{
	int cbb = cb - 128;
	int crr = cr - 128;
	*r = (pj_u8)pj_clamp(y + ((359 * crr) >> 8));
	*g = (pj_u8)pj_clamp(y - (( 88 * cbb + 183 * crr) >> 8));
	*b = (pj_u8)pj_clamp(y + ((454 * cbb) >> 8));
}

/* MintVID: one 8x8 luma block and the chroma samples covering it. The chroma
 * terms are worked out once per sample, however many pixels share it. */
#define PJ_CLIP_LOW 256
static pj_u8 gClipStore[PJ_CLIP_LOW + 256 + 256];
static short gCrR[256], gCbB[256];
static int gCrG[256], gCbG[256];
static int gColourReady;

static void pj_colour_init(void)
{
	int i;
	if (gColourReady)
		return;
	for (i = 0; i < (int)sizeof(gClipStore); i++)
		gClipStore[i] = (pj_u8)pj_clamp(i - PJ_CLIP_LOW);
	for (i = 0; i < 256; i++) {
		gCrR[i] = (short)((359 * (i - 128)) >> 8);
		gCbB[i] = (short)((454 * (i - 128)) >> 8);
		gCrG[i] = 183 * (i - 128);
		gCbG[i] = 88 * (i - 128);
	}
	gColourReady = 1;
}

static void pj_colour_block(const pj_u8 *y, const pj_u8 *cb, const pj_u8 *cr,
	int hShift, int vShift, pj_u8 *r, pj_u8 *g, pj_u8 *b)
{
	int row, x;
	for (row = 0; row < 8; row++) {
		const pj_u8 *cbp = cb + (row >> vShift) * 8;
		const pj_u8 *crp = cr + (row >> vShift) * 8;
		for (x = 8 >> hShift; x > 0; x--) {
			int cbv = *cbp++;
			int crv = *crp++;
			const pj_u8 *cr_r = gClipStore + PJ_CLIP_LOW + gCrR[crv];
			const pj_u8 *c_g = gClipStore + PJ_CLIP_LOW -
				((gCbG[cbv] + gCrG[crv]) >> 8);
			const pj_u8 *cb_b = gClipStore + PJ_CLIP_LOW + gCbB[cbv];
			int v = *y++;
			*r++ = cr_r[v];
			*g++ = c_g[v];
			*b++ = cb_b[v];
			if (hShift) {
				v = *y++;
				*r++ = cr_r[v];
				*g++ = c_g[v];
				*b++ = cb_b[v];
			}
		}
	}
}

static void pj_reset_dc(void)
{
	int i;
	for (i = 0; i < PJPG_MAX_COMPONENTS; i++)
		gComp[i].dc = 0;
}

static unsigned char pj_consume_restart(void)
{
	int marker;
	gBitsLeft = 0;
	gBitBuf = 0;
	if (gMarker)
		marker = gMarker;
	else {
		do {
			if (gScanPos >= gJpegSize)
				return PJPG_BAD_RESTART_MARKER;
			marker = gJpegData[gScanPos++];
		} while (marker != 0xFF);
		do {
			if (gScanPos >= gJpegSize)
				return PJPG_BAD_RESTART_MARKER;
			marker = gJpegData[gScanPos++];
		} while (marker == 0xFF);
	}
	gMarker = PJPG_MARKER_NONE;
	if (marker != 0xD0 + gNextRestart)
		return PJPG_BAD_RESTART_MARKER;
	gNextRestart = (gNextRestart + 1) & 7;
	gRestartLeft = gRestartInterval;
	pj_reset_dc();
	return 0;
}

static unsigned char pj_parse_jpeg(void)
{
	unsigned char status;
	int marker;
	int sawSOF = 0;
	if (pj_read_byte() != 0xFF || pj_read_byte() != 0xD8)
		return PJPG_NOT_JPEG;
	for (;;) {
		marker = pj_next_marker();
		if (marker < 0)
			return PJPG_UNEXPECTED_MARKER;
		switch (marker) {
		case 0xC0:
			status = pj_read_sof0();
			if (status)
				return status;
			sawSOF = 1;
			break;
		case 0xC2:
			return PJPG_UNSUPPORTED_MODE;
		case 0xC4:
			status = pj_read_dht();
			if (status)
				return status;
			break;
		case 0xDB:
			status = pj_read_dqt();
			if (status)
				return status;
			break;
		case 0xDD:
			status = pj_read_dri();
			if (status)
				return status;
			break;
		case 0xDA:
			if (!sawSOF)
				return PJPG_UNEXPECTED_MARKER;
			return pj_read_sos();
		case 0xD9:
			return PJPG_UNEXPECTED_MARKER;
		case 0xEE:
			status = pj_read_app14();
			if (status)
				return status;
			break;
		default:
			if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
				return PJPG_UNEXPECTED_MARKER;
			{
				int len = pj_read_be16();
				if (len < 2 || pj_skip((unsigned long)(len - 2)))
					return PJPG_BAD_VARIABLE_MARKER;
			}
			break;
		}
	}
}

static void pj_start(pjpeg_image_info_t *pInfo, unsigned char reduce)
{
	int i;
	gReduce = reduce ? 1 : 0;
	pjpeg_decode_free();
	pj_range_init();
	memset(pInfo, 0, sizeof(*pInfo));
	memset(gQuantValid, 0, sizeof(gQuantValid));
	/* MintVID: the tables themselves stay, for pj_read_dht() to reuse. */
	for (i = 0; i < PJPG_MAX_TABLES; i++)
		gHuff[0][i].valid = gHuff[1][i].valid = 0;
	memset(gComp, 0, sizeof(gComp));
	gJpegSize = 0;
	gPos = 0;
	gMcuIndex = 0;
	gRestartInterval = 0;
	gAppTransform = -1;
}

static unsigned char pj_open(pjpeg_image_info_t *pInfo)
{
	unsigned char status = pj_parse_jpeg();
	if (status)
		return status;
	pInfo->m_width = gWidth;
	pInfo->m_height = gHeight;
	pInfo->m_comps = gNumComps;
	pInfo->m_MCUSPerRow = gMcuPerRow;
	pInfo->m_MCUSPerCol = gMcuPerCol;
	pInfo->m_MCUWidth = gMcuW;
	pInfo->m_MCUHeight = gMcuH;
	if (gNumComps == 1)
		pInfo->m_scanType = PJPG_GRAYSCALE;
	else if (gMaxH == 1 && gMaxV == 1)
		pInfo->m_scanType = PJPG_YH1V1;
	else if (gMaxH == 2 && gMaxV == 1)
		pInfo->m_scanType = PJPG_YH2V1;
	else if (gMaxH == 1 && gMaxV == 2)
		pInfo->m_scanType = PJPG_YH1V2;
	else
		pInfo->m_scanType = PJPG_YH2V2;
	pInfo->m_pMCUBufR = gMCUBufR;
	pInfo->m_pMCUBufG = gMCUBufG;
	pInfo->m_pMCUBufB = gMCUBufB;
	pj_reset_dc();
	return 0;
}

unsigned char pjpeg_decode_init(pjpeg_image_info_t *pInfo,
	pjpeg_need_bytes_callback_t pNeed_bytes_callback, void *pCallback_data,
	unsigned char reduce)
{
	unsigned char tmp[PJPG_IN_CHUNK];
	unsigned char got;
	unsigned long cap = 0;
	if (!pInfo || !pNeed_bytes_callback)
		return PJPG_NOT_JPEG;
	pj_start(pInfo, reduce);
	for (;;) {
		if (pNeed_bytes_callback(tmp, sizeof(tmp), &got, pCallback_data))
			return PJPG_STREAM_READ_ERROR;
		if (!got)
			break;
		if (gJpegSize + got > cap) {
			unsigned long newCap = cap ? cap * 2 : 4096;
			pj_u8 *p;
			while (newCap < gJpegSize + got)
				newCap *= 2;
			p = (pj_u8 *)realloc(gJpegOwned, newCap);
			if (!p)
				return PJPG_NOTENOUGHMEM;
			gJpegOwned = p;
			gJpegData = p;
			cap = newCap;
		}
		memcpy(gJpegOwned + gJpegSize, tmp, got);
		gJpegSize += got;
	}
	return pj_open(pInfo);
}

unsigned char pjpeg_decode_init_mem(pjpeg_image_info_t *pInfo,
	const unsigned char *data, unsigned long size)
{
	if (!pInfo || !data)
		return PJPG_NOT_JPEG;
	pj_start(pInfo, 0);
	gJpegData = data;
	gJpegSize = size;
	return pj_open(pInfo);
}

/* The restart marker due before this MCU, if any. */
static unsigned char pj_begin_mcu(void)
{
	if (gMcuIndex >= gMcuPerRow * gMcuPerCol)
		return PJPG_NO_MORE_BLOCKS;
	if (gRestartInterval && gRestartLeft == 0)
		return pj_consume_restart();
	return 0;
}

static void pj_end_mcu(void)
{
	gMcuIndex++;
	if (gRestartInterval)
		gRestartLeft--;
}

unsigned char pjpeg_decode_mcu_yuv420(unsigned char *y, int y_stride,
	unsigned char *cb, unsigned char *cr, int c_stride)
{
	unsigned char status = pj_begin_mcu();
	int bx, by, ci;
	if (status)
		return status;
	if (gNumComps == 4)
		return PJPG_UNSUPPORTED_COLORSPACE;
	for (by = 0; by < gComp[0].v; by++)
		for (bx = 0; bx < gComp[0].h; bx++) {
			status = pj_decode_block(0, y + by * 8 * y_stride + bx * 8,
				y_stride, gRange[PJ_LUMA]);
			if (status)
				return status;
		}
	for (ci = 1; ci < 3; ci++) {
		pj_u8 *out = ci == 1 ? cb : cr;
		pj_u8 block[64];
		const pj_u8 *p = block;
		int hstep = gComp[0].h == 2 ? 1 : 2;
		int vstep = gComp[0].v == 2 ? 1 : 2;
		int x, row;
		if (gNumComps == 1) {
			for (row = 0; row < 4; row++)
				memset(out + row * c_stride, 128, 4);
			continue;
		}
		if (hstep == 1 && vstep == 1) {
			status = pj_decode_block(ci, out, c_stride, gRange[PJ_CHROMA]);
			if (status)
				return status;
			continue;
		}
		/* More chroma than 4:2:0 has: average it down. */
		status = pj_decode_block(ci, block, 8, gRange[PJ_CHROMA]);
		if (status)
			return status;
		for (row = 0; row < 8; row += vstep, p += 8 * vstep, out += c_stride)
			for (x = 0; x < 8; x += hstep)
				out[hstep == 2 ? x >> 1 : x] = (pj_u8)((p[x] +
					p[x + hstep - 1] + p[x + 8 * (vstep - 1)] +
					p[x + 8 * (vstep - 1) + hstep - 1] + 2) >> 2);
	}
	pj_end_mcu();
	return 0;
}

unsigned char pjpeg_decode_mcu(void)
{
	pj_u8 yBlocks[4][64];
	pj_u8 cbBlock[64];
	pj_u8 crBlock[64];
	int bx, by, i;
	unsigned char status;
	const pj_u8 *full = gRange[PJ_FULL];
	status = pj_begin_mcu();
	if (status)
		return status;
	if (gNumComps == 1) {
		status = pj_decode_block(0, gMCUBufR, 8, full);
		if (status)
			return status;
	} else if (gNumComps == 4) {
		/* CMYK/YCCK, all components 1x1 (enforced in pj_read_sof0): decode the
		 * four 8x8 blocks and convert to RGB.  Adobe CMYK data is stored
		 * inverted, so with stored samples C,M,Y,K the result is simply
		 * R=C*K/255, G=M*K/255, B=Y*K/255.  For YCCK (Adobe transform 2) the
		 * first three components are the inverted CMY carried as YCbCr, so run
		 * the YCbCr->RGB step first and treat its output as C,M,Y. */
		for (i = 0; i < 4; i++) {
			status = pj_decode_block(i, yBlocks[i], 8, full);
			if (status)
				return status;
		}
		for (i = 0; i < 64; i++) {
			int c, m, yv, k = yBlocks[3][i];
			if (gAppTransform == 2) {
				pj_u8 rr, gg, bb;
				pj_ycbcr_to_rgb(yBlocks[0][i], yBlocks[1][i], yBlocks[2][i],
					&rr, &gg, &bb);
				c = rr; m = gg; yv = bb;
			} else {
				c = yBlocks[0][i]; m = yBlocks[1][i]; yv = yBlocks[2][i];
			}
			gMCUBufR[i] = (pj_u8)((c * k + 127) / 255);
			gMCUBufG[i] = (pj_u8)((m * k + 127) / 255);
			gMCUBufB[i] = (pj_u8)((yv * k + 127) / 255);
		}
	} else {
		int bi = 0;
		for (by = 0; by < gComp[0].v; by++) {
			for (bx = 0; bx < gComp[0].h; bx++) {
				status = pj_decode_block(0, yBlocks[bi++], 8, full);
				if (status)
					return status;
			}
		}
		status = pj_decode_block(1, cbBlock, 8, full);
		if (status)
			return status;
		status = pj_decode_block(2, crBlock, 8, full);
		if (status)
			return status;
		pj_colour_init();
		bi = 0;
		for (by = 0; by < gComp[0].v; by++)
			for (bx = 0; bx < gComp[0].h; bx++, bi++) {
				int chroma = (by * 32) + bx * 4;
				pj_colour_block(yBlocks[bi], cbBlock + chroma, crBlock + chroma,
					gComp[0].h - 1, gComp[0].v - 1, gMCUBufR + bi * 64,
					gMCUBufG + bi * 64, gMCUBufB + bi * 64);
			}
	}
	pj_end_mcu();
	return 0;
}

void pjpeg_decode_free(void)
{
	free(gJpegOwned);
	gJpegOwned = 0;
	gJpegData = 0;
	gJpegSize = 0;
}
