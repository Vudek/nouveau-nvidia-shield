// SPDX-License-Identifier: MIT
/*
 * GK20A has no VRAM, so gf100_ltc_oneinit_tag_ram() has no place for the
 * compression tags. Keep them in system memory, like NVIDIA's driver does.
 */
#include "priv.h"

#include <core/mm.h>
#include <subdev/fb.h>
#include <subdev/timer.h>

#include <linux/dma-mapping.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>

bool nvkm_gk20a_comp;

static bool gk20a_ltc_comp;
MODULE_PARM_DESC(tegra_comp, "Compress render targets on GK20A, experimental (default: false)");
module_param_named(tegra_comp, gk20a_ltc_comp, bool, 0400);

/* One covers 128 KiB, and line 0 is unused, so this is enough for 1023.9 MiB */
#define GK20A_LTC_TAGS		8192

/*
 * NVIDIA's size formula gives about 146 bytes per tag line here. With a store
 * of that size, something outside of it was overwritten on a Mi Pad. Use the
 * size of gf100_ltc_oneinit_tag_ram() instead, and put guards around it to
 * notice if the GPU still writes past it.
 */
#define GK20A_LTC_GUARD		SZ_64K
#define GK20A_LTC_GUARD_FILL	0xa5

#define GK20A_LTC_CBC_CLEAN		0x00000001
#define GK20A_LTC_CBC_INVALIDATE	0x00000002
#define GK20A_LTC_CBC_CLEAR		0x00000004

/* Like cbc_ctrl() in NVIDIA's driver: set the bit, each slice clears its own */
static void
gk20a_ltc_cbc_start(struct nvkm_ltc *ltc, u32 op, u32 start, u32 limit)
{
	struct nvkm_device *device = ltc->subdev.device;

	nvkm_wr32(device, 0x17e8cc, start & 0x1ffff);
	nvkm_wr32(device, 0x17e8d0, limit & 0x1ffff);
	nvkm_mask(device, 0x17e8c8, op, op);
}

static int
gk20a_ltc_cbc_wait_op(struct nvkm_ltc *ltc, u32 op)
{
	struct nvkm_device *device = ltc->subdev.device;
	int c, s, ret = 0;

	for (c = 0; c < ltc->ltc_nr; c++) {
		for (s = 0; s < ltc->lts_nr; s++) {
			const u32 addr = 0x1410c8 + c * 0x2000 + s * 0x400;

			if (nvkm_msec(device, 2000,
				      _warn = false;
				      if (!(nvkm_rd32(device, addr) & op))
					      break;
				      usleep_range(1, 2);
				      ) < 0) {
				nvkm_error(&ltc->subdev,
					   "compression tag operation %x timed out\n",
					   op);
				ret = -ETIMEDOUT;
			}
		}
	}
	return ret;
}

/*
 * Write back the L2 first, since that can change tags. Then the tags, and what
 * they left in the L2. The caller holds ltc->mutex. If the GPU is off, this was
 * done when it stopped.
 */
static int
gk20a_ltc_write_back(struct nvkm_ltc *ltc)
{
	int ret, err;

	ret = nvkm_ltc_drain(ltc);

	/* The GPU can't be turned off while this is held */
	scoped_guard(mutex, &ltc->cache_lock) {
		if (ltc->off)
			return ret;
		gk20a_ltc_cbc_start(ltc, GK20A_LTC_CBC_CLEAN, 0, ltc->num_tags - 1);
		err = gk20a_ltc_cbc_wait_op(ltc, GK20A_LTC_CBC_CLEAN);
	}

	return nvkm_ltc_drain(ltc) ?: err ?: ret;
}

/* Keeps the tags from being freed while the check reads them */
static DEFINE_MUTEX(gk20a_ltc_check_mutex);
static struct nvkm_ltc *gk20a_ltc_checked;
static const char *gk20a_ltc_no_tags = "off";

static int
gk20a_ltc_check_get(char *buf, const struct kernel_param *kp)
{
	struct nvkm_ltc *ltc;
	const u8 *low, *store, *high;
	u32 size, used, bad = 0, i;
	int ret;

	guard(mutex)(&gk20a_ltc_check_mutex);

	ltc = gk20a_ltc_checked;
	if (!ltc)
		return sysfs_emit(buf, "%s\n", gk20a_ltc_no_tags);

	/* The newest tags can still be in the GPU's caches */
	scoped_guard(mutex, &ltc->mutex)
		ret = gk20a_ltc_write_back(ltc);

	size = ltc->tag_size - 2 * GK20A_LTC_GUARD;
	low = ltc->tag_cpu;
	store = low + GK20A_LTC_GUARD;
	high = store + size;

	for (i = 0; i < GK20A_LTC_GUARD; i++) {
		bad += low[i] != GK20A_LTC_GUARD_FILL;
		bad += high[i] != GK20A_LTC_GUARD_FILL;
	}

	for (used = size; used && !store[used - 1]; used--)
		;

	return sysfs_emit(buf, "%s: %u guard bytes changed, %u of %u bytes used%s\n",
			  bad ? "BAD" : "ok", bad, used, size,
			  ret ? ", newest tags are missing: write-back failed" : "");
}

static const struct kernel_param_ops gk20a_ltc_check_ops = {
	.get = gk20a_ltc_check_get,
};
MODULE_PARM_DESC(tegra_comp_check, "Check if the GPU wrote past the GK20A compression tags");
module_param_cb(tegra_comp_check, &gk20a_ltc_check_ops, NULL, 0400);

static int
gk20a_ltc_oneinit(struct nvkm_ltc *ltc)
{
	struct nvkm_device *device = ltc->subdev.device;
	struct nvkm_fb *fb = device->fb;
	u32 align, size;
	u64 base;
	int ret;

	/* Compression happens in the L2, so it's no use without that. */
	ret = gf100_ltc_oneinit(ltc);
	if (ret || !fb || !gk20a_ltc_comp || !nouveau_tegra_l2cache)
		return ret;

	/* The unit of the base address register */
	align = ltc->ltc_nr * 0x800;
	size = ALIGN(GK20A_LTC_TAGS / 64 * 0x6000 + align, SZ_64K) +
	       2 * GK20A_LTC_GUARD;

	ltc->tag_cpu = dma_alloc_coherent(device->dev, size, &ltc->tag_dma,
					  GFP_KERNEL);
	if (!ltc->tag_cpu) {
		nvkm_warn(&ltc->subdev, "no memory for compression tags\n");
		gk20a_ltc_no_tags = "off, no memory for the tags";
		return 0;
	}
	ltc->tag_size = size;
	memset(ltc->tag_cpu, GK20A_LTC_GUARD_FILL, GK20A_LTC_GUARD);
	memset(ltc->tag_cpu + size - GK20A_LTC_GUARD, GK20A_LTC_GUARD_FILL,
	       GK20A_LTC_GUARD);

	base = DIV_ROUND_UP_ULL((u64)ltc->tag_dma + GK20A_LTC_GUARD, align);
	ltc->tag_base = base;
	ltc->num_tags = GK20A_LTC_TAGS;

	scoped_guard(mutex, &gk20a_ltc_check_mutex)
		gk20a_ltc_checked = ltc;

	/* NVIDIA's driver doesn't use tag line 0 either */
	nvkm_mm_fini(&fb->tags.mm);
	ret = nvkm_mm_init(&fb->tags.mm, 0, 1, ltc->num_tags - 1, 1);
	nvkm_gk20a_comp = !ret;
	return ret;
}

static void
gk20a_ltc_dtor(struct nvkm_ltc *ltc)
{
	if (ltc->tag_cpu) {
		nvkm_gk20a_comp = false;
		scoped_guard(mutex, &gk20a_ltc_check_mutex)
			gk20a_ltc_checked = NULL;

		dma_free_coherent(ltc->subdev.device->dev, ltc->tag_size,
				  ltc->tag_cpu, ltc->tag_dma);
	}
}

static void
gk20a_ltc_cbc_wait(struct nvkm_ltc *ltc)
{
	gk20a_ltc_cbc_wait_op(ltc, GK20A_LTC_CBC_CLEAR);
}

static void
gk20a_ltc_init(struct nvkm_ltc *ltc)
{
	struct nvkm_device *device = ltc->subdev.device;

	gk104_ltc_init(ltc);
	if (!ltc->num_tags)
		return;

	/* EVICTED_CB and ILLEGAL_COMPSTAT are off in NVIDIA's driver too */
	nvkm_mask(device, 0x17e820, 0x00300000, 0x00000000);

	/* Drop tags that are cached from before */
	gk20a_ltc_cbc_start(ltc, GK20A_LTC_CBC_INVALIDATE, 0, ltc->num_tags - 1);
	gk20a_ltc_cbc_wait_op(ltc, GK20A_LTC_CBC_INVALIDATE);
}

/* The GPU can lose power now, and gk20a_ltc_init() drops cached tags. */
static void
gk20a_ltc_fini(struct nvkm_ltc *ltc)
{
	if (!ltc->num_tags)
		return;

	guard(mutex)(&ltc->mutex);
	if (gk20a_ltc_write_back(ltc))
		nvkm_error(&ltc->subdev, "failed to write back compressed buffers\n");
}

static void
gk20a_ltc_cbc_clear(struct nvkm_ltc *ltc, u32 start, u32 limit)
{
	/*
	 * The L2 can have dirty lines of a freed buffer that had these tags.
	 * Writing them back later would change the tags again.
	 */
	if (nvkm_ltc_drain(ltc))
		nvkm_error(&ltc->subdev, "flush before clearing tags failed\n");
	gk20a_ltc_cbc_start(ltc, GK20A_LTC_CBC_CLEAR, start, limit);
}

static const struct nvkm_ltc_func
gk20a_ltc = {
	.dtor = gk20a_ltc_dtor,
	.oneinit = gk20a_ltc_oneinit,
	.init = gk20a_ltc_init,
	.fini = gk20a_ltc_fini,
	.intr = gf100_ltc_intr,
	.cbc_clear = gk20a_ltc_cbc_clear,
	.cbc_wait = gk20a_ltc_cbc_wait,
	.zbc_color = 16,
	.zbc_depth = 16,
	.zbc_clear_color = gf100_ltc_zbc_clear_color,
	.zbc_clear_depth = gf100_ltc_zbc_clear_depth,
	.invalidate = gf100_ltc_invalidate,
	.flush = gf100_ltc_flush,
};

int
gk20a_ltc_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_ltc **pltc)
{
	return nvkm_ltc_new_(&gk20a_ltc, device, type, inst, pltc);
}
