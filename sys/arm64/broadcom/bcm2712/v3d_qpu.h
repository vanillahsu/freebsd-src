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
 * Programs of the tests, for the shader cores (QPUs) of the V3D 7.1.
 *
 * An instruction has 64 bits and controls two ALUs.  These programs only use
 * the "add" ALU.  Each instruction works on 16 values at once.
 */

#ifndef _V3D_QPU_H_
#define	_V3D_QPU_H_

#define	QPU_SIG_NONE		0
#define	QPU_SIG_THRSW		1	/* Thread switch */
#define	QPU_SIG_LDTMU		4	/* Load the result of a memory read */
#define	QPU_SIG_LDUNIFRF	12	/* Load the next uniform */
#define	QPU_SIG_SMALL_IMM_A	14	/* The first operand is a constant */
#define	QPU_SIG_SMALL_IMM_B	15	/* The second operand is a constant */

#define	QPU_OP_ADD		56
#define	QPU_OP_SHL		124
#define	QPU_OP_OR		182
#define	QPU_OP_XOR		183
#define	QPU_OP_NOP		187	/* Second operand: function */
#define	 QPU_NOP_NOP		0
#define	 QPU_NOP_EIDX		2	/* Number of the value, 0 to 15 */
#define	 QPU_NOP_TMUWT		15	/* Wait for memory writes */
#define	QPU_OP_LDVPM		188	/* First operand: index of the value */
#define	QPU_OP_STVPM		190	/* The same, second operand: value */
#define	QPU_OP_MUL_NOP		14	/* With 63 as its second operand */

/* Destinations: registers, or with this bit special addresses */
#define	QPU_MAGIC		0x40
#define	QPU_NULL		(QPU_MAGIC | 6)
#define	QPU_TLB			(QPU_MAGIC | 7)		/* Tile buffer */
#define	QPU_TLBU		(QPU_MAGIC | 8)		/* With a uniform */
#define	QPU_TMUD		(QPU_MAGIC | 11)	/* Data to write */
#define	QPU_TMUA		(QPU_MAGIC | 12)	/* Address, starts it */

/* The field "cond" has the destination of the signals that load a register. */
#define	QPU_INSN(sig, cond, op, dst, a, b)				\
	((uint64_t)QPU_OP_MUL_NOP << 58 | (uint64_t)(sig) << 53 |	\
	(uint64_t)(cond) << 46 | 1ul << 45 |				\
	(uint64_t)(((dst) & QPU_MAGIC) != 0) << 44 |			\
	(uint64_t)(QPU_NULL & 0x3f) << 38 |				\
	(uint64_t)((dst) & 0x3f) << 32 | (uint64_t)(op) << 24 |		\
	63ul << 12 | (uint64_t)(a) << 6 | (uint64_t)(b))

#define	QPU_ALU(op, dst, a, b)	QPU_INSN(QPU_SIG_NONE, 0, op, dst, a, b)
#define	QPU_ALU_IMM(op, dst, a, imm)					\
	QPU_INSN(QPU_SIG_SMALL_IMM_B, 0, op, dst, a, imm)
#define	QPU_MOV(dst, a)		QPU_ALU(QPU_OP_OR, dst, a, a)
#define	QPU_FN(fn, dst)		QPU_ALU(QPU_OP_NOP, dst, 0, fn)
#define	QPU_SIGNAL(sig, dst)						\
	QPU_INSN(sig, dst, QPU_OP_NOP, QPU_NULL, 0, QPU_NOP_NOP)
#define	QPU_NOP			QPU_SIGNAL(QPU_SIG_NONE, 0)
/* More than any result needs to arrive.  Speed doesn't matter here. */
#define	QPU_WAIT		QPU_NOP, QPU_NOP
/* The first pair marks the last switch, the next one ends the program. */
#define	QPU_END								\
	QPU_SIGNAL(QPU_SIG_THRSW, 0), QPU_SIGNAL(QPU_SIG_THRSW, 0),	\
	QPU_NOP, QPU_NOP, QPU_SIGNAL(QPU_SIG_THRSW, 0),			\
	QPU_NOP, QPU_NOP, QPU_NOP

/*
 * The programs use no register above 15, there are at least as many in each
 * mode.  At the start register 3 has the number of the workgroup.  Its upper
 * half and register 2 are for the other dimensions, which are not used.
 */

/* index = workgroup * 16 + number of the value */
#define	QPU_INDEX(dst)							\
	QPU_FN(QPU_NOP_EIDX, 7), QPU_WAIT,				\
	QPU_ALU_IMM(QPU_OP_SHL, dst, 3, 4), QPU_WAIT,			\
	QPU_ALU(QPU_OP_ADD, dst, dst, 7), QPU_WAIT

/* output[index] = (index * 257) ^ key; uniforms: output, key */
static const uint64_t v3d_prog_fill[] = {
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 5), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 6), QPU_WAIT,
	QPU_INDEX(8),
	QPU_ALU_IMM(QPU_OP_SHL, 9, 8, 2), QPU_WAIT,
	QPU_ALU(QPU_OP_ADD, 11, 5, 9), QPU_WAIT,
	QPU_ALU_IMM(QPU_OP_SHL, 12, 8, 8), QPU_WAIT,
	QPU_ALU(QPU_OP_ADD, 12, 12, 8), QPU_WAIT,
	QPU_ALU(QPU_OP_XOR, 12, 12, 6), QPU_WAIT,
	QPU_MOV(QPU_TMUD, 12),
	QPU_MOV(QPU_TMUA, 11),
	QPU_FN(QPU_NOP_TMUWT, QPU_NULL),
	QPU_END
};

/* output[index] = (input[index] + index) ^ key; uniforms: input, output, key */
static const uint64_t v3d_prog_copy[] = {
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 4), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 5), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 6), QPU_WAIT,
	QPU_INDEX(8),
	QPU_ALU_IMM(QPU_OP_SHL, 9, 8, 2), QPU_WAIT,
	QPU_ALU(QPU_OP_ADD, 10, 4, 9), QPU_WAIT,
	QPU_ALU(QPU_OP_ADD, 11, 5, 9), QPU_WAIT,
	QPU_MOV(QPU_TMUA, 10),
	QPU_SIGNAL(QPU_SIG_THRSW, 0), QPU_NOP, QPU_NOP,
	QPU_SIGNAL(QPU_SIG_LDTMU, 12), QPU_WAIT,
	QPU_ALU(QPU_OP_ADD, 12, 12, 8), QPU_WAIT,
	QPU_ALU(QPU_OP_XOR, 12, 12, 6), QPU_WAIT,
	QPU_MOV(QPU_TMUD, 12),
	QPU_MOV(QPU_TMUA, 11),
	QPU_FN(QPU_NOP_TMUWT, QPU_NULL),
	QPU_END
};

/*
 * Shaders of the triangle test.  For each vertex the memory of the vertex
 * pipeline (VPM) has eight values from the attributes: depth, 1/W, screen X and
 * Y, and the clip coordinates X, Y, Z and W.  The outputs take the same place,
 * so all inputs are read first.
 */
#define	QPU_LDVPM(dst, n)						\
	QPU_INSN(QPU_SIG_SMALL_IMM_A, 0, QPU_OP_LDVPM, dst, n, 0), QPU_WAIT
#define	QPU_STVPM(n, src)						\
	QPU_INSN(QPU_SIG_SMALL_IMM_A, 0, QPU_OP_STVPM, 0, n, src)
/* The end of a program that has started after its last thread switch */
#define	QPU_END_SINGLE							\
	QPU_WAIT, QPU_SIGNAL(QPU_SIG_THRSW, 0),				\
	QPU_NOP, QPU_NOP, QPU_NOP

/* For the binner: the clip coordinates and the screen X and Y */
static const uint64_t v3d_prog_coord[] = {
	QPU_LDVPM(4, 4), QPU_LDVPM(5, 5), QPU_LDVPM(6, 6), QPU_LDVPM(7, 7),
	QPU_LDVPM(8, 2), QPU_LDVPM(9, 3),
	QPU_STVPM(0, 4), QPU_STVPM(1, 5), QPU_STVPM(2, 6), QPU_STVPM(3, 7),
	QPU_STVPM(4, 8), QPU_STVPM(5, 9),
	QPU_END_SINGLE
};

/* For the renderer: screen X and Y, depth and 1/W */
static const uint64_t v3d_prog_vertex[] = {
	QPU_LDVPM(4, 2), QPU_LDVPM(5, 3), QPU_LDVPM(6, 0), QPU_LDVPM(7, 1),
	QPU_STVPM(0, 4), QPU_STVPM(1, 5), QPU_STVPM(2, 6), QPU_STVPM(3, 7),
	QPU_END_SINGLE
};

/*
 * One colour for all pixels; uniforms: the four components, then the
 * configuration.  The tile buffer can only be used after the last switch.
 */
static const uint64_t v3d_prog_fragment[] = {
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 5), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 6), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 7), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_LDUNIFRF, 8), QPU_WAIT,
	QPU_SIGNAL(QPU_SIG_THRSW, 0), QPU_SIGNAL(QPU_SIG_THRSW, 0),
	QPU_NOP, QPU_NOP,
	QPU_MOV(QPU_TLBU, 5),
	QPU_MOV(QPU_TLB, 6),
	QPU_MOV(QPU_TLB, 7),
	QPU_MOV(QPU_TLB, 8),
	QPU_SIGNAL(QPU_SIG_THRSW, 0),
	QPU_NOP, QPU_NOP, QPU_NOP
};
/* Render target 0, one value per pixel, four components of 32 bits */
#define	V3D_TLB_CONFIG		0xffffff3f

/* The usual encoding of an instruction that does nothing */
_Static_assert(QPU_NOP == 0x38003186bb03f000ul, "wrong instruction format");

#endif /* !_V3D_QPU_H_ */
