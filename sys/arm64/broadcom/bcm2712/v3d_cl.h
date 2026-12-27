/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Command lists of the render test, for the V3D 7.1.
 *
 * The binner sorts the primitives of a frame into one list for each tile.  The
 * renderer then clears its tile buffer, runs the generic tile list for each
 * tile, which calls the list of the binner, and stores the result.  Without a
 * triangle the tiles only get the clear colour.
 *
 * A packet is one byte with its number, and fields in little-endian order.
 */

#ifndef _V3D_CL_H_
#define	_V3D_CL_H_

#define	CL_FLUSH		4	/* End of the binning */
#define	CL_START_BINNING	6
#define	CL_END_OF_RENDERING	13
#define	CL_RETURN		18
#define	CL_FLUSH_VCD_CACHE	19
#define	CL_GENERIC_TILE_LIST	20	/* Start and end */
#define	CL_BRANCH_IMPLICIT	21	/* To the list of the binner */
#define	CL_SUPERTILE_COORDS	23
#define	CL_CLEAR_RENDER_TARGETS	25
#define	CL_END_OF_LOADS		26
#define	CL_END_OF_TILE		27
#define	CL_STORE		29
#define	 CL_STORE_NONE		8	/* No buffer */
#define	 CL_STORE_RGBA8UI	(34ul << 12)
#define	 CL_STORE_STRIDE(x)	((uint64_t)(x) << 28)
#define	CL_TRIANGLES_ARRAY	36	/* Primitive, number and first vertex */
#define	 CL_TRIANGLES		4
#define	CL_INSTANCE_ID		54
#define	CL_PRIM_LIST_FORMAT	56
#define	 CL_LIST_TRIANGLES	2
#define	CL_SHADER_STATE		64	/* Address, number of attributes */
#define	CL_VCM_CACHE_SIZE	71	/* For the binner and the renderer */
#define	CL_BLEND_ENABLES	83
#define	CL_COLOR_WRITE_MASKS	87	/* A bit set: not written */
#define	CL_ZERO_CENTROID	88
#define	CL_SAMPLE_STATE		91
#define	 CL_SAMPLE_ALL		(0x3f80ul << 16 | 0xf)
#define	CL_OCCLUSION_QUERY	92
#define	CL_CFG_BITS		96
#define	 CL_CFG_FRONT		(1u << 0)
#define	 CL_CFG_BACK		(1u << 1)
#define	 CL_CFG_DEPTH_ALWAYS	(7u << 12)
#define	 CL_CFG_CLIP_ZERO_ONE	(2u << 22)
#define	CL_ZERO_FLAT_SHADE	97
#define	CL_ZERO_NOPERSPECTIVE	99
#define	CL_CLIP_WINDOW		107	/* Left, bottom, width, height */
#define	CL_VIEWPORT_OFFSET	108	/* In 1/256 of a pixel */
#define	CL_CLIPPER_Z_PLANES	109	/* Minimum and maximum */
#define	CL_CLIPPER_XY		110	/* Half size in 1/64 of a pixel */
#define	CL_CLIPPER_Z		111	/* Scale and offset */
#define	CL_LAYERS		119	/* Number minus one */
#define	CL_BINNING_CFG		120
#define	 CL_BINNING_INITIAL_128	(1ul << 2)
#define	 CL_BINNING_TILE_64X64	(3ul << 8 | 3ul << 11)
#define	 CL_BINNING_WIDTH(x)	((uint64_t)((x) - 1) << 32)
#define	 CL_BINNING_HEIGHT(x)	((uint64_t)((x) - 1) << 48)
#define	CL_RENDERING_CFG	121
#define	 CL_RENDERING_COMMON	0	/* One render target */
#define	 CL_RENDERING_WIDTH(x)	((uint64_t)(x) << 8)
#define	 CL_RENDERING_HEIGHT(x)	((uint64_t)(x) << 24)
#define	 CL_RENDERING_NO_EARLY_Z (1ul << 46)
#define	 CL_RENDERING_TILE_64X64 (3ul << 52 | 3ul << 55)
#define	 CL_RENDERING_ZS_CLEAR	1
#define	 CL_RENDERING_Z(x)	((uint64_t)(x) << 16)
#define	 CL_RENDERING_TARGET	2	/* Number 0, 32 bits per pixel */
/* In units of 16 bytes for two rows of a tile, minus one */
#define	 CL_RENDERING_STRIDE(x)	((uint64_t)((x) / 2 - 1) << 18)
#define	 CL_RENDERING_8UI	(20ul << 27)	/* Clamped */
#define	 CL_RENDERING_COLOR(x)	((uint64_t)(x) << 32)
#define	CL_SUPERTILE_CFG	122	/* Of one tile each */
#define	 CL_SUPERTILE_FRAME(x, y)					\
	((uint64_t)(x) << 16 | (uint64_t)(y) << 24 |			\
	(uint64_t)(x) << 32 | (uint64_t)(y) << 44)
#define	CL_TILE_LIST_BASE	123
#define	CL_TILE_COORDS		124
#define	CL_TILE_COORDS_IMPLICIT	125
#define	CL_TILE_LIST_INITIAL	126
#define	 CL_TILE_LIST_128	1
#define	 CL_TILE_LIST_CHAINED	(1u << 2)

#define	V3D_TILE_SIZE		64	/* Pixels, for 32 bits each */
#define	V3D_TILE_LIST_SIZE	128	/* First block of the binner's lists */
#define	V3D_TILE_STATE_SIZE	256
/* The V3D reads this far beyond the end of a list. */
#define	V3D_CL_READAHEAD	1024

/*
 * Shader state record, followed by the attributes.  The sizes in the VPM are in
 * units of eight values for each vertex.  The inputs and outputs share it.
 */
#define	V3D_SHADER_CLIPPING	(1u << 1)
/* The place depends on the revision of the V3D 7.1. */
#define	V3D_SHADER_NO_POINT_LINE(rev)	((rev) >= 10 ? 1u << 21 : 1u << 18)
#define	V3D_SHADER_CS_OUTPUT(x)	((x) << 0)
#define	V3D_SHADER_VS_OUTPUT(x)	((x) << 16)
#define	V3D_SHADER_4_THREADS	(1u << 0)
#define	V3D_SHADER_SINGLE_SEG	(1u << 1)
struct v3d_shader_record {
	uint32_t	flags;
	uint32_t	vpm;
	uint32_t	fragment;
	uint32_t	fragment_uniforms;
	uint32_t	vertex;
	uint32_t	vertex_uniforms;
	uint32_t	coord;
	uint32_t	coord_uniforms;
	struct {
		uint32_t	address;
		uint32_t	format;
		uint32_t	stride;
		uint32_t	max_index;
	} attr[2];
};
/* Four values of 32 bits that are not converted, for both shaders */
#define	V3D_ATTR_RAW4		(6u << 2 | 1u << 5 | 1u << 7 | 4u << 8 | 4u << 12)

/* The number n * 2^exp in the format of a 32-bit floating-point number */
static inline uint32_t
v3d_float(int64_t n, int exp)
{
	uint64_t m;
	uint32_t sign;

	if (n == 0)
		return (0);
	sign = n < 0 ? 1u << 31 : 0;
	m = n < 0 ? -n : n;
	exp += 127 + 23;
	for (; m >= 1u << 24; m >>= 1)
		exp++;
	for (; m < 1u << 23; m <<= 1)
		exp--;
	return (sign | (uint32_t)exp << 23 | ((uint32_t)m & 0x7fffff));
}

/* A list in the memory of the CPU, and its address in the V3D */
struct v3d_cl {
	volatile uint8_t	*p;
	uint32_t		va;
	uint32_t		len;
};

static inline void
v3d_cl_add(struct v3d_cl *cl, uint8_t packet, uint64_t fields, int size)
{
	cl->p[cl->len++] = packet;
	for (; size > 0; size--, fields >>= 8)
		cl->p[cl->len++] = (uint8_t)fields;
}

static inline void
v3d_cl_add_store(struct v3d_cl *cl, uint64_t fields, uint32_t va)
{
	int i;

	v3d_cl_add(cl, CL_STORE, fields, 8);
	for (i = 0; i < 4; i++)
		cl->p[cl->len++] = (uint8_t)(va >> (8 * i));
}

/* One triangle.  The depth goes from 0 to 1 and is not compared. */
static inline void
v3d_cl_triangle(struct v3d_cl *cl, uint32_t width, uint32_t height,
    uint32_t record)
{
	v3d_cl_add(cl, CL_CLIP_WINDOW, (uint64_t)width << 32 |
	    (uint64_t)height << 48, 8);
	v3d_cl_add(cl, CL_CFG_BITS, CL_CFG_FRONT | CL_CFG_BACK |
	    CL_CFG_DEPTH_ALWAYS | CL_CFG_CLIP_ZERO_ONE, 3);
	v3d_cl_add(cl, CL_CLIPPER_XY, v3d_float(width * 32, 0) |
	    (uint64_t)v3d_float(height * 32, 0) << 32, 8);
	v3d_cl_add(cl, CL_CLIPPER_Z, v3d_float(1, 0), 8);
	v3d_cl_add(cl, CL_CLIPPER_Z_PLANES, (uint64_t)v3d_float(1, 0) << 32, 8);
	v3d_cl_add(cl, CL_VIEWPORT_OFFSET, width * 128 |
	    (uint64_t)(height * 128) << 32, 8);
	v3d_cl_add(cl, CL_BLEND_ENABLES, 0, 1);
	v3d_cl_add(cl, CL_COLOR_WRITE_MASKS, 0, 4);
	v3d_cl_add(cl, CL_ZERO_FLAT_SHADE, 0, 0);
	v3d_cl_add(cl, CL_ZERO_NOPERSPECTIVE, 0, 0);
	v3d_cl_add(cl, CL_ZERO_CENTROID, 0, 0);
	v3d_cl_add(cl, CL_OCCLUSION_QUERY, 0, 4);
	v3d_cl_add(cl, CL_SAMPLE_STATE, CL_SAMPLE_ALL, 4);
	v3d_cl_add(cl, CL_VCM_CACHE_SIZE, 4 | 4 << 4, 1);
	v3d_cl_add(cl, CL_SHADER_STATE, record | 2, 4);
	v3d_cl_add(cl, CL_TRIANGLES_ARRAY, CL_TRIANGLES | 3ul << 8, 8);
	cl->p[cl->len++] = 0;		/* The rest of the first vertex */
}

/* Without a triangle the record is 0. */
static inline void
v3d_cl_binning(struct v3d_cl *cl, uint32_t width, uint32_t height,
    uint32_t record)
{
	v3d_cl_add(cl, CL_LAYERS, 0, 1);
	v3d_cl_add(cl, CL_BINNING_CFG, CL_BINNING_INITIAL_128 |
	    CL_BINNING_TILE_64X64 | CL_BINNING_WIDTH(width) |
	    CL_BINNING_HEIGHT(height), 8);
	v3d_cl_add(cl, CL_FLUSH_VCD_CACHE, 0, 0);
	v3d_cl_add(cl, CL_START_BINNING, 0, 0);
	if (record != 0)
		v3d_cl_triangle(cl, width, height, record);
	v3d_cl_add(cl, CL_FLUSH, 0, 0);
}

/* What is done for each tile: stores it to an image without tiling. */
static inline void
v3d_cl_generic(struct v3d_cl *cl, uint32_t image, uint32_t stride,
    bool triangle)
{
	v3d_cl_add(cl, CL_TILE_COORDS_IMPLICIT, 0, 0);
	v3d_cl_add(cl, CL_END_OF_LOADS, 0, 0);
	if (triangle) {
		/* The list of the binner expects these. */
		v3d_cl_add(cl, CL_PRIM_LIST_FORMAT, CL_LIST_TRIANGLES, 1);
		v3d_cl_add(cl, CL_INSTANCE_ID, 0, 4);
	}
	v3d_cl_add(cl, CL_BRANCH_IMPLICIT, 0, 1);
	v3d_cl_add_store(cl, CL_STORE_RGBA8UI | CL_STORE_STRIDE(stride),
	    image);
	/* For the next tile */
	if (triangle)
		v3d_cl_add(cl, CL_CLEAR_RENDER_TARGETS, 0, 0);
	v3d_cl_add(cl, CL_END_OF_TILE, 0, 0);
	v3d_cl_add(cl, CL_RETURN, 0, 0);
}

static inline void
v3d_cl_rendering(struct v3d_cl *cl, const struct v3d_cl *generic,
    uint32_t tile_lists, uint32_t width, uint32_t height, uint32_t color)
{
	uint32_t i, tiles_x, tiles_y, x, y;

	tiles_x = (width + V3D_TILE_SIZE - 1) / V3D_TILE_SIZE;
	tiles_y = (height + V3D_TILE_SIZE - 1) / V3D_TILE_SIZE;

	v3d_cl_add(cl, CL_RENDERING_CFG, CL_RENDERING_COMMON |
	    CL_RENDERING_WIDTH(width) | CL_RENDERING_HEIGHT(height) |
	    CL_RENDERING_NO_EARLY_Z | CL_RENDERING_TILE_64X64, 8);
	v3d_cl_add(cl, CL_RENDERING_CFG, CL_RENDERING_TARGET |
	    CL_RENDERING_STRIDE(V3D_TILE_SIZE) | CL_RENDERING_8UI |
	    CL_RENDERING_COLOR(color), 8);
	/* This has to be the last one.  1.0, as a floating-point number */
	v3d_cl_add(cl, CL_RENDERING_CFG, CL_RENDERING_ZS_CLEAR |
	    CL_RENDERING_Z(0x3f800000), 8);
	v3d_cl_add(cl, CL_TILE_LIST_INITIAL, CL_TILE_LIST_CHAINED |
	    CL_TILE_LIST_128, 1);
	v3d_cl_add(cl, CL_TILE_LIST_BASE, tile_lists, 4);
	v3d_cl_add(cl, CL_SUPERTILE_CFG, CL_SUPERTILE_FRAME(tiles_x, tiles_y),
	    8);
	/* The hardware needs two empty tiles first.  One of them clears. */
	for (i = 0; i < 2; i++) {
		v3d_cl_add(cl, CL_TILE_COORDS, 0, 3);
		v3d_cl_add(cl, CL_END_OF_LOADS, 0, 0);
		v3d_cl_add_store(cl, CL_STORE_NONE, 0);
		if (i == 0)
			v3d_cl_add(cl, CL_CLEAR_RENDER_TARGETS, 0, 0);
		v3d_cl_add(cl, CL_END_OF_TILE, 0, 0);
	}
	v3d_cl_add(cl, CL_FLUSH_VCD_CACHE, 0, 0);
	v3d_cl_add(cl, CL_GENERIC_TILE_LIST, generic->va |
	    (uint64_t)(generic->va + generic->len) << 32, 8);
	for (y = 0; y < tiles_y; y++) {
		for (x = 0; x < tiles_x; x++)
			v3d_cl_add(cl, CL_SUPERTILE_COORDS, x | y << 8, 2);
	}
	v3d_cl_add(cl, CL_END_OF_RENDERING, 0, 0);
}

#endif /* !_V3D_CL_H_ */
