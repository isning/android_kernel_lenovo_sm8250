// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2015-2018, The Linux Foundation. All rights reserved.
 */

#include <drm/drm_managed.h>

#include "dpu_hwio.h"
#include "dpu_hw_catalog.h"
#include "dpu_hw_lm.h"
#include "dpu_hw_dspp.h"
#include "dpu_kms.h"

/* DSPP_IGC (v3.1: OPMODE in DSPP_n + 0x0, LUT RAM in DSPP_TOP at MDP + 0x300) */
#define DSPP_TOP_IGC_OFFSET 0x300
#define DSPP_TOP_IGC_LEN 0x80
#define IGC_EN BIT(0)
#define IGC_DIS 0
#define IGC_INDEX_UPDATE BIT(25)
#define IGC_DATA_MASK GENMASK(11, 0)
#define IGC_C0_OFF 0x0
#define IGC_C1_OFF 0x4
#define IGC_C2_OFF 0x8

/* DSPP_PCC */
#define PCC_EN BIT(0)
#define PCC_DIS 0
#define PCC_RED_C_OFF 0x04
#define PCC_GREEN_C_OFF 0x08
#define PCC_BLUE_C_OFF 0x0C
#define PCC_RED_R_OFF 0x10
#define PCC_RED_G_OFF 0x1C
#define PCC_RED_B_OFF 0x28
#define PCC_GREEN_R_OFF 0x14
#define PCC_GREEN_G_OFF 0x20
#define PCC_GREEN_B_OFF 0x2C
#define PCC_BLUE_R_OFF 0x18
#define PCC_BLUE_G_OFF 0x24
#define PCC_BLUE_B_OFF 0x30

/* DSPP_GC */
#define GC_EN BIT(0)
#define GC_DIS 0
#define GC_8B_ROUND_EN BIT(1)
#define GC_C0_OFF 0x4
#define GC_C0_INDEX_OFF 0x8
#define GC_C1_OFF 0xc
#define GC_C1_INDEX_OFF 0x10
#define GC_C2_OFF 0x14
#define GC_C2_INDEX_OFF 0x18
#define GC_LUT_SWAP_OFF 0x1c

static void dpu_setup_dspp_igc(struct dpu_hw_dspp *ctx,
			       const struct dpu_hw_igc_lut *igc_lut)
{
	u32 base, dspp_mask, val;
	int i;

	if (!ctx || !ctx->cap->sblk->igc.len)
		return;

	base = ctx->cap->sblk->igc.base;
	if (!igc_lut) {
		DPU_REG_WRITE(&ctx->hw, base, IGC_DIS);
		return;
	}

	if (ctx->idx < DSPP_0 || ctx->idx >= DSPP_MAX)
		return;

	dspp_mask = (~(0x10000000U << (ctx->idx - DSPP_0))) & 0xf0000000U;

	for (i = 0; i < IGC_TBL_LEN; i++) {
		val = (igc_lut->c0[i] & IGC_DATA_MASK) | dspp_mask;
		if (i == 0)
			val |= IGC_INDEX_UPDATE;
		DPU_REG_WRITE(&ctx->hw_top, IGC_C0_OFF, val);
	}
	for (i = 0; i < IGC_TBL_LEN; i++) {
		val = (igc_lut->c1[i] & IGC_DATA_MASK) | dspp_mask;
		if (i == 0)
			val |= IGC_INDEX_UPDATE;
		DPU_REG_WRITE(&ctx->hw_top, IGC_C1_OFF, val);
	}
	for (i = 0; i < IGC_TBL_LEN; i++) {
		val = (igc_lut->c2[i] & IGC_DATA_MASK) | dspp_mask;
		if (i == 0)
			val |= IGC_INDEX_UPDATE;
		DPU_REG_WRITE(&ctx->hw_top, IGC_C2_OFF, val);
	}

	DPU_REG_WRITE(&ctx->hw, base, IGC_EN);
}

static void dpu_setup_dspp_gc(struct dpu_hw_dspp *ctx,
			      const struct dpu_hw_gc_lut *gc_lut)
{
	u32 base, reg;
	int i;

	if (!ctx || !ctx->cap->sblk->gc.len)
		return;
	base = ctx->cap->sblk->gc.base;
	if (!base)
		return;
	if (!gc_lut) {
		DPU_REG_WRITE(&ctx->hw, base, GC_DIS);
		return;
	}
	DPU_REG_WRITE(&ctx->hw, base + GC_C0_INDEX_OFF, 0);
	DPU_REG_WRITE(&ctx->hw, base + GC_C1_INDEX_OFF, 0);
	DPU_REG_WRITE(&ctx->hw, base + GC_C2_INDEX_OFF, 0);
	for (i = 0; i < PGC_TBL_LEN; i++) {
		DPU_REG_WRITE(&ctx->hw, base + GC_C0_OFF, gc_lut->c0[i]);
		DPU_REG_WRITE(&ctx->hw, base + GC_C1_OFF, gc_lut->c1[i]);
		DPU_REG_WRITE(&ctx->hw, base + GC_C2_OFF, gc_lut->c2[i]);
	}
	DPU_REG_WRITE(&ctx->hw, base + GC_LUT_SWAP_OFF, BIT(0));
	reg = GC_EN | ((gc_lut->flags & PGC_8B_ROUND) ? GC_8B_ROUND_EN : 0);
	DPU_REG_WRITE(&ctx->hw, base, reg);
}

static void dpu_setup_dspp_pcc(struct dpu_hw_dspp *ctx,
			       const struct dpu_hw_pcc_cfg *cfg)
{
	u32 base;

	if (!ctx) {
		DRM_ERROR("invalid ctx %p\n", ctx);
		return;
	}

	base = ctx->cap->sblk->pcc.base;

	if (!base) {
		DRM_ERROR("invalid ctx %p pcc base 0x%x\n", ctx, base);
		return;
	}

	if (!cfg) {
		DRM_DEBUG_DRIVER("disable pcc feature\n");
		DPU_REG_WRITE(&ctx->hw, base, PCC_DIS);
		return;
	}

	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_C_OFF, 0);
	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_C_OFF, 0);
	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_C_OFF, 0);

	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_R_OFF, cfg->r.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_G_OFF, cfg->r.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_RED_B_OFF, cfg->r.b);

	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_R_OFF, cfg->g.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_G_OFF, cfg->g.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_GREEN_B_OFF, cfg->g.b);

	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_R_OFF, cfg->b.r);
	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_G_OFF, cfg->b.g);
	DPU_REG_WRITE(&ctx->hw, base + PCC_BLUE_B_OFF, cfg->b.b);

	DPU_REG_WRITE(&ctx->hw, base, PCC_EN);
}

/**
 * dpu_hw_dspp_init() - Initializes the DSPP hw driver object.
 * should be called once before accessing every DSPP.
 * @dev:  Corresponding device for devres management
 * @cfg:  DSPP catalog entry for which driver object is required
 * @addr: Mapped register io address of MDP
 * Return: pointer to structure or ERR_PTR
 */
struct dpu_hw_dspp *dpu_hw_dspp_init(struct drm_device *dev,
				     const struct dpu_dspp_cfg *cfg,
				     void __iomem *addr)
{
	struct dpu_hw_dspp *c;

	if (!addr)
		return ERR_PTR(-EINVAL);

	c = drmm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	c->hw.blk_addr = addr + cfg->base;
	c->hw.log_mask = DPU_DBG_MASK_DSPP;
	c->hw_top.blk_addr = addr + DSPP_TOP_IGC_OFFSET;
	c->hw_top.log_mask = DPU_DBG_MASK_DSPP;

	/* Assign ops */
	c->idx = cfg->id;
	c->cap = cfg;
	if (c->cap->sblk->igc.len)
		c->ops.setup_igc = dpu_setup_dspp_igc;
	if (c->cap->sblk->pcc.len)
		c->ops.setup_pcc = dpu_setup_dspp_pcc;
	if (c->cap->sblk->gc.len)
		c->ops.setup_gc = dpu_setup_dspp_gc;

	return c;
}
