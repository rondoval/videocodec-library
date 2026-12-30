/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_regs.h - the registers and the tile record of the PiSP Back End, the
 * picture processor of the Raspberry Pi 5 (BCM2712), as far as pisp.codec
 * uses them.
 *
 * Written from Raspberry Pi's "Raspberry Pi Image Signal Processor (PiSP)
 * Specification", draft 0.5: chapter 5 (picture formats) and chapter 7 (the
 * Back End).  Each group names its section there.  The names are this
 * file's own.
 *
 * Offsets are in bytes from the block's first register.  Registers are 32
 * bits wide and little-endian (iomem.h's mmio_read32() and mmio_write32()).
 *
 * Terms used here and in the rest of pisp.codec:
 *
 *   block    the Back End itself, as a piece of hardware
 *   job      one picture to convert: the registers that configure the
 *            conversion, and the list of tiles
 *   tile     a rectangle of the picture.  The block converts a picture one
 *            tile at a time, because it can buffer only a limited width
 *   branch   the block has two output branches behind a common input half.
 *            Each can crop, scale and write a picture of its own.
 *            pisp.codec uses one branch per job
 *   CCM      colour correction matrix: a matrix stage before the branches
 *   CSC      colour space conversion: a second matrix stage in each branch
 *   phase    where between two input pixels a scaler starts, as a fraction
 *            of an input pixel
 *   C0, D0   the two revisions of the BCM2712.  Their blocks have the minor
 *            versions 0 and 1 and differ in the output formats
 */
#ifndef PISP_REGS_H
#define PISP_REGS_H

#include <exec/types.h>

#include <bits.h>
#include <types.h>

/* ---- control and status (7.5.1) ------------------------------------------------------ */

#define PISP_REG_VERSION 0x0000u
#define PISP_VERSION_MINOR_MASK 0x0000000Fu       /* 0: BCM2712 C0, 1: D0 */
#define PISP_VERSION_MAJOR_MASK 0x000000F0u
#define PISP_VERSION_TILE_WIDTH_MASK 0x0000FF00u  /* the widest tile, in units of 16 pixels, minus one */
#define PISP_VERSION_DOWNSCALERS_MASK 0x00F00000u /* bit n: output branch n has a downscaler */

#define PISP_REG_CONTROL 0x0004u
#define PISP_CONTROL_QUEUE BIT(0) /* queue the job the registers describe */
#define PISP_CONTROL_COPY BIT(1)  /* with QUEUE: the job uses the current registers, not the previous job's */
#define PISP_CONTROL_ABORT BIT(2) /* stop the running job and drop the queued one; an interrupt follows if there was one */
#define PISP_CONTROL_TILES_SHIFT 16 /* with QUEUE: the number of tiles, 8 bits */

#define PISP_REG_TILE_ADDR_LO 0x0008u /* address of the job's tile records (struct pisp_tile), one after the other */
#define PISP_REG_TILE_ADDR_HI 0x000Cu

#define PISP_REG_STATUS 0x0010u
#define PISP_STATUS_QUEUED BIT(0) /* a job is waiting: no other can be queued */
#define PISP_STATUS_ACTIVE BIT(1) /* a job is running */
#define PISP_STATUS_BUSY (PISP_STATUS_QUEUED | PISP_STATUS_ACTIVE)

#define PISP_REG_BATCH_STATUS 0x0014u
#define PISP_BATCH_DONE_MASK 0x000000FFu /* jobs finished, modulo 256 */

#define PISP_REG_INTERRUPT_EN 0x0018u
#define PISP_REG_INTERRUPT_STATUS 0x001Cu /* write 1 to clear */
#define PISP_INTERRUPT_END BIT(0)         /* a job is finished, its last pixel in memory */
#define PISP_INTERRUPT_START BIT(1)       /* a job started */

#define PISP_REG_AXI 0x0020u
/* the specification asks for these three bits on minor version 1; other versions ignore them */
#define PISP_AXI_MINOR1 (BIT(22) | BIT(21) | BIT(20))

/* ---- addresses (7.5.2): one pair of low and high word per plane ------------------------ */

#define PISP_REG_INPUT_ADDR 0x0040u   /* three planes */
#define PISP_REG_OUTPUT_ADDR(branch) (0x0078u + 0x18u * (branch)) /* three planes per output branch */
#define PISP_ADDR_PLANE_STEP 8u       /* from one plane's pair to the next */
#define PISP_ADDR_HIGH 4u             /* from a pair's low word to its high word */

/* ---- enable bits of the stages (7.5.3) ------------------------------------------------- */

#define PISP_REG_BAYER_ENABLE 0x00B0u /* the half for camera sensor data: not used here */
#define PISP_REG_RGB_ENABLE 0x00B4u   /* the half for pictures of three channels */
#define PISP_RGB_INPUT BIT(0) /* read the input picture straight into this half */
#define PISP_RGB_CCM BIT(1)
#define PISP_RGB_CSC(branch) BIT(9 + (branch))
#define PISP_RGB_DOWNSCALE(branch) BIT(12 + (branch))
#define PISP_RGB_RESAMPLE(branch) BIT(15 + (branch))
#define PISP_RGB_OUTPUT(branch) BIT(18 + (branch))

/* ---- the input picture (7.5.4) ------------------------------------------------------- */

#define PISP_REG_INPUT_SIZE 0x00BCu /* height in the high half, width in the low */
#define PISP_REG_INPUT_FORMAT 0x00C0u
#define PISP_REG_INPUT_STRIDE 0x00C4u  /* bytes from row to row of the first plane; for a column format, from column to column */
#define PISP_REG_INPUT_STRIDE2 0x00C8u /* the same for the other planes */

/* ---- a picture's format, in the input's and the outputs' format registers (5.2, 7.5.4, 7.5.44) */

#define PISP_FORMAT_BITS_8 0u
#define PISP_FORMAT_BITS_10 1u                /* three samples in a 32-bit word */
#define PISP_FORMAT_BITS_MASK 3u
#define PISP_FORMAT_SEMI_PLANAR (1u << 4)     /* the first channel a plane, the other two interleaved in a second */
#define PISP_FORMAT_PLANAR (2u << 4)          /* one plane per channel */
#define PISP_FORMAT_PLANARITY_MASK (3u << 4)  /* 0: one plane, the channels interleaved */
#define PISP_FORMAT_422 (1u << 8)
#define PISP_FORMAT_420 (2u << 8)
#define PISP_FORMAT_SAMPLING_MASK (3u << 8)   /* 0: 4:4:4 */
#define PISP_FORMAT_ORDER BIT(12)             /* interleaved 4:2:2: the first channel second (U Y V Y) */
#define PISP_FORMAT_32BPP BIT(20)             /* three interleaved 8-bit channels in four bytes; minor version 1 and up */
#define PISP_FORMAT_PAD_FF BIT(21)            /* output only: write 0xFF to the fourth byte */
#define PISP_FORMAT_COLUMNS BIT(29)           /* 4:2:0 in columns of 128 bytes; the specification calls it "wallpaper" */
#define PISP_FORMAT_THREE_CHANNELS BIT(30)

#define PISP_COLUMN_BYTES 128u     /* bytes in one row of a column */
#define PISP_COLUMN_SAMPLES_8 128u /* samples in it at 8 bits */
#define PISP_COLUMN_SAMPLES_10 96u /* samples in it at 10 bits */

/* ---- the matrices (7.5.28, 7.5.38, 7.5.39): y = M x + C -------------------------------- */

#define PISP_REG_CCM_MATRIX 0x14C8u  /* five words, two coefficients in each: S4.10 in 16 bits each */
/* the offsets follow (PISP_MATRIX_TO_OFFSETS): three words, S19.10; minor version 0 uses only bits 26:0 (S17.10) */
#define PISP_REG_CSC_MATRIX(branch) (0x171Cu + 0x20u * (branch)) /* one per output branch */
#define PISP_MATRIX_TO_OFFSETS 0x14u /* from a matrix's first word to its offsets */
#define PISP_MATRIX_ONE 1024      /* 1.0 as a coefficient */
#define PISP_MATRIX_FRACTION 10u  /* the fraction bits of coefficients and offsets */
#define PISP_MATRIX_COEFFS 9u
#define PISP_MATRIX_OFFSETS 3u
#define PISP_OFFSET_BITS_MINOR0 27u /* bits of an offset that minor version 0 uses, sign included */

/* ---- the scalers (7.5.40 to 7.5.43) -------------------------------------------------- */

#define PISP_REG_DOWNSCALE_SCALE(branch) (0x175Cu + 8u * (branch)) /* input over output, 4096 for 1: vertical in the high half */
#define PISP_DOWNSCALE_TO_RECIP 4u /* offset of the reciprocal, output over input, packed the same way */
#define PISP_REG_RESAMPLE_SCALE(branch) (0x176Cu + 0xC4u * (branch)) /* (input - 1) over (output - 1), packed the same way */
#define PISP_RESAMPLE_TO_COEFFS 4u /* offset of the filter: 16 phases of three words, two S2.10 coefficients in each */
#define PISP_SCALE_SHIFT 12u
#define PISP_SCALE_ONE (1u << PISP_SCALE_SHIFT)
#define PISP_SCALE_VERTICAL_SHIFT 16
#define PISP_RESAMPLE_PHASES 16u
#define PISP_RESAMPLE_TAPS 6u
#define PISP_RESAMPLE_COEFFS (PISP_RESAMPLE_PHASES * PISP_RESAMPLE_TAPS)
#define PISP_DOWNSCALE_MIN 2u /* the downscaler's smallest factor other than 1 */
#define PISP_DOWNSCALE_MAX 8u /* ... and its largest */
#define PISP_RESAMPLE_MIN (PISP_SCALE_ONE / 16u) /* the resampler's smallest factor (libpisp's limit) */
#define PISP_RESAMPLE_END (PISP_SCALE_ONE * 16u) /* ... and the first one that is too large */

/* ---- the outputs (7.5.44, 7.5.45): one group of registers per branch ------------------- */

#define PISP_REG_OUTPUT(branch) (0x18F4u + 0x1Cu * (branch))
#define PISP_OUTPUT_SIZE 0x00u
#define PISP_OUTPUT_FORMAT 0x04u
#define PISP_OUTPUT_STRIDE 0x08u
#define PISP_OUTPUT_STRIDE2 0x0Cu
#define PISP_OUTPUT_TRANSFORM 0x10u
#define PISP_OUTPUT_CLIP 0x14u  /* the first channel's highest value in the high half, lowest in the low */
#define PISP_OUTPUT_CLIP2 0x18u /* the same for the other channels */
#define PISP_CLIP_NONE (0xFFFFu << 16) /* no clipping: highest 65535, lowest 0 */

/* ---- limits (5.3, 5.4, 7.3.2, 7.4.1) -------------------------------------------------- */

#define PISP_TILE_ROWS_MAX 3072u     /* the most rows of a tile (libpisp's choice) */
#define PISP_TILE_MIN 16u            /* the smallest width and height of a tile at every stage, and so of a picture */
#define PISP_PLANAR_ALIGN 16u        /* alignment in bytes of a planar input picture's address and strides */
#define PISP_COLUMN_ALIGN 128u       /* alignment in bytes of a column picture's address and strides */
#define PISP_OUTPUT_ALIGN_MIN 16u    /* required alignment in bytes of an output address and of a tile's place in the output */
#define PISP_OUTPUT_ALIGN_BEST 64u   /* the alignment that suits the memory system best */
#define PISP_OUTPUT_STRIDE_ALIGN 64u /* required alignment in bytes of an output's stride (7.3.2) */

/* ---- a tile's record (7.4): read by the block from memory, little-endian ---------------- */

#define PISP_TILE_CHANNELS 3u
#define PISP_TILE_BRANCHES 2u
#define PISP_TILE_BYTES 160u

/* The picture's edges a tile lies on (struct pisp_tile's edges) */
#define PISP_TILE_EDGE_LEFT BIT(0)
#define PISP_TILE_EDGE_RIGHT BIT(1)
#define PISP_TILE_EDGE_TOP BIT(2)
#define PISP_TILE_EDGE_BOTTOM BIT(3)

/*
 * One tile's record.  An array over PISP_TILE_BRANCHES has one entry per
 * output branch.  The phases are arrays by channel, then by branch, as
 * libpisp fills them.  The specification's tables put the branch first, but
 * the hardware gives correct pictures with libpisp's order.
 */
struct pisp_tile
{
	u8 edges;                                                       /* PISP_TILE_EDGE_* */
	u8 reserved1[3];
	__le32 input_addr_offset;                                       /* bytes from the input address to the tile's first pixel */
	__le32 input_addr_offset2;                                      /* the same in the chroma planes */
	__le16 input_x, input_y;                                        /* the tile's place in the input picture, in pixels */
	__le16 input_width, input_height;                               /* the pixels read */
	u8 reserved2[32];                                               /* fields of stages that are not used */
	__le16 crop_x_start[PISP_TILE_BRANCHES];                        /* pixels the branch cuts off the tile's left ... */
	__le16 crop_x_end[PISP_TILE_BRANCHES];                          /* ... and right */
	__le16 crop_y_start[PISP_TILE_BRANCHES];                        /* rows it cuts off the top ... */
	__le16 crop_y_end[PISP_TILE_BRANCHES];                          /* ... and bottom */
	__le16 downscale_phase_x[PISP_TILE_CHANNELS][PISP_TILE_BRANCHES]; /* U0.12 */
	__le16 downscale_phase_y[PISP_TILE_CHANNELS][PISP_TILE_BRANCHES];
	__le16 resample_in_width[PISP_TILE_BRANCHES];                   /* the size of what the resampler receives */
	__le16 resample_in_height[PISP_TILE_BRANCHES];
	__le16 resample_phase_x[PISP_TILE_CHANNELS][PISP_TILE_BRANCHES]; /* U1.12 */
	__le16 resample_phase_y[PISP_TILE_CHANNELS][PISP_TILE_BRANCHES];
	__le16 output_x[PISP_TILE_BRANCHES];                            /* the tile's place in the output picture, in pixels */
	__le16 output_y[PISP_TILE_BRANCHES];
	__le16 output_width[PISP_TILE_BRANCHES];                        /* the pixels written */
	__le16 output_height[PISP_TILE_BRANCHES];
	__le32 output_addr_offset[PISP_TILE_BRANCHES];                  /* bytes from the output address to the first pixel written */
	__le32 output_addr_offset2[PISP_TILE_BRANCHES];                 /* the same in the chroma planes: not used */
	u8 reserved3[4];
};
_Static_assert(sizeof(struct pisp_tile) == PISP_TILE_BYTES, "a tile's record is 160 bytes");
_Static_assert(__builtin_offsetof(struct pisp_tile, crop_x_start) == 52, "the crop is at byte 52 of a tile's record");
_Static_assert(__builtin_offsetof(struct pisp_tile, output_addr_offset) == 140, "the output's place is at byte 140 of a tile's record");

#endif /* PISP_REGS_H */
