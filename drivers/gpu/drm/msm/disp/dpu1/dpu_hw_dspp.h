/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 */

#ifndef _DPU_HW_DSPP_H
#define _DPU_HW_DSPP_H

struct dpu_hw_dspp;

/**
 * struct dpu_hw_pcc_coeff - PCC coefficient structure for each color
 *                            component.
 * @r: red coefficient.
 * @g: green coefficient.
 * @b: blue coefficient.
 */
struct dpu_hw_pcc_coeff {
	__u32 r;
	__u32 g;
	__u32 b;
};

/**
 * struct dpu_hw_pcc_cfg - pcc feature structure
 * @r: red output row coefficients.
 * @g: green output row coefficients.
 * @b: blue output row coefficients.
 */
struct dpu_hw_pcc_cfg {
	struct dpu_hw_pcc_coeff r;
	struct dpu_hw_pcc_coeff g;
	struct dpu_hw_pcc_coeff b;
};

#define DPU_IGC_LUT_SIZE 256
#define IGC_TBL_LEN 256

struct dpu_hw_igc_lut {
	__u32 c0[IGC_TBL_LEN];
	__u32 c1[IGC_TBL_LEN];
	__u32 c2[IGC_TBL_LEN];
};

#define DPU_GAMMA_LUT_SIZE 1024
#define PGC_TBL_LEN 512
#define PGC_8B_ROUND BIT(0)

struct dpu_hw_gc_lut {
	__u64 flags;
	__u32 c0[PGC_TBL_LEN];
	__u32 c1[PGC_TBL_LEN];
	__u32 c2[PGC_TBL_LEN];
};

enum dpu_dspp_lut_mode {
	DPU_DSPP_LUT_UNINIT = 0,
	DPU_DSPP_LUT_DISABLED,
	DPU_DSPP_LUT_SRGB,
	DPU_DSPP_LUT_USER,
};

/**
 * struct dpu_hw_dspp_ops - interface to the dspp hardware driver functions
 * Caller must call the init function to get the dspp context for each dspp
 * Assumption is these functions will be called after clocks are enabled
 */
struct dpu_hw_dspp_ops {
	void (*setup_igc)(struct dpu_hw_dspp *ctx,
			  const struct dpu_hw_igc_lut *igc_lut);
	void (*setup_pcc)(struct dpu_hw_dspp *ctx,
			  const struct dpu_hw_pcc_cfg *cfg);
	void (*setup_gc)(struct dpu_hw_dspp *ctx,
			 const struct dpu_hw_gc_lut *gc_lut);
};

/**
 * struct dpu_hw_dspp - dspp description
 * @base: Hardware block base structure
 * @hw: Block hardware details
 * @hw_top: Shared DSPP_TOP register map (MDP + 0x300) for IGC LUT RAM
 * @idx: DSPP index
 * @cap: Pointer to layer_cfg
 * @ops: Pointer to operations possible for this DSPP
 */
struct dpu_hw_dspp {
	struct dpu_hw_blk base;
	struct dpu_hw_blk_reg_map hw;
	struct dpu_hw_blk_reg_map hw_top;

	/* dspp */
	int idx;
	const struct dpu_dspp_cfg *cap;

	/* Cached hardware state to avoid redundant per-frame LUT/PCC MMIO */
	enum dpu_dspp_lut_mode igc_mode;
	enum dpu_dspp_lut_mode gc_mode;
	u32 igc_blob_id;
	u32 gc_blob_id;
	bool pcc_valid;
	bool pcc_enabled;
	struct dpu_hw_pcc_cfg last_pcc;

	/* Ops */
	struct dpu_hw_dspp_ops ops;
};

static inline void dpu_hw_dspp_invalidate_cache(struct dpu_hw_dspp *ctx)
{
	if (!ctx)
		return;
	ctx->igc_mode = DPU_DSPP_LUT_UNINIT;
	ctx->gc_mode = DPU_DSPP_LUT_UNINIT;
	ctx->igc_blob_id = 0;
	ctx->gc_blob_id = 0;
	ctx->pcc_valid = false;
	ctx->pcc_enabled = false;
}

/**
 * to_dpu_hw_dspp - convert base object dpu_hw_base to container
 * @hw: Pointer to base hardware block
 * return: Pointer to hardware block container
 */
static inline struct dpu_hw_dspp *to_dpu_hw_dspp(struct dpu_hw_blk *hw)
{
	return container_of(hw, struct dpu_hw_dspp, base);
}

struct dpu_hw_dspp *dpu_hw_dspp_init(struct drm_device *dev,
				     const struct dpu_dspp_cfg *cfg,
				     void __iomem *addr);

#endif /*_DPU_HW_DSPP_H */
