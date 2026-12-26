// SPDX-License-Identifier: MIT
/*
 * GK20A has no VRAM, so gf100_ltc_oneinit_tag_ram() has no place for the
 * compression tags. Keep them in system memory, like NVIDIA's driver does.
 */
#include "priv.h"

#include <core/mm.h>
#include <subdev/fb.h>

#include <linux/dma-mapping.h>
#include <linux/moduleparam.h>
#include <linux/sysfs.h>

bool nvkm_gk20a_comp;
MODULE_PARM_DESC(tegra_comp, "Compress render targets on GK20A, experimental (default: false)");
module_param_named(tegra_comp, nvkm_gk20a_comp, bool, 0400);

/* One tag line covers 128 KiB, so this is enough for 1 GiB of buffers */
#define GK20A_LTC_TAGS		8192

/*
 * NVIDIA's size formula gives about 146 bytes per tag line here. With a store
 * of that size, something outside of it was overwritten on a Mi Pad. Use the
 * size of gf100_ltc_oneinit_tag_ram() instead, and put guards around it to
 * notice if the GPU still writes past it.
 */
#define GK20A_LTC_GUARD		SZ_64K
#define GK20A_LTC_GUARD_FILL	0xa5

static struct nvkm_ltc *gk20a_ltc_checked;

static int
gk20a_ltc_check_get(char *buf, const struct kernel_param *kp)
{
	struct nvkm_ltc *ltc = READ_ONCE(gk20a_ltc_checked);
	const u8 *low, *store, *high;
	u32 size, used, bad = 0, i;

	if (!ltc)
		return sysfs_emit(buf, "off\n");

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

	return sysfs_emit(buf, "%s: %u guard bytes changed, %u of %u bytes used\n",
			  bad ? "BAD" : "ok", bad, used, size);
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

	ret = gf100_ltc_oneinit(ltc);
	if (ret || !nvkm_gk20a_comp)
		return ret;

	/* The unit of the base address register */
	align = ltc->ltc_nr * 0x800;
	size = ALIGN(GK20A_LTC_TAGS / 64 * 0x6000 + align, SZ_64K) +
	       2 * GK20A_LTC_GUARD;

	ltc->tag_cpu = dma_alloc_coherent(device->dev, size, &ltc->tag_dma,
					  GFP_KERNEL);
	if (!ltc->tag_cpu) {
		nvkm_warn(&ltc->subdev, "no memory for compression tags\n");
		return 0;
	}
	ltc->tag_size = size;
	memset(ltc->tag_cpu, GK20A_LTC_GUARD_FILL, GK20A_LTC_GUARD);
	memset(ltc->tag_cpu + size - GK20A_LTC_GUARD, GK20A_LTC_GUARD_FILL,
	       GK20A_LTC_GUARD);

	base = DIV_ROUND_UP_ULL((u64)ltc->tag_dma + GK20A_LTC_GUARD, align);
	ltc->tag_base = base;
	ltc->num_tags = GK20A_LTC_TAGS;
	WRITE_ONCE(gk20a_ltc_checked, ltc);

	/* NVIDIA's driver doesn't use tag line 0 either */
	nvkm_mm_fini(&fb->tags.mm);
	return nvkm_mm_init(&fb->tags.mm, 0, 1, ltc->num_tags - 1, 1);
}

static void
gk20a_ltc_dtor(struct nvkm_ltc *ltc)
{
	if (ltc->tag_cpu) {
		WRITE_ONCE(gk20a_ltc_checked, NULL);
		dma_free_coherent(ltc->subdev.device->dev, ltc->tag_size,
				  ltc->tag_cpu, ltc->tag_dma);
	}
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
	nvkm_wr32(device, 0x17e8cc, 0);
	nvkm_wr32(device, 0x17e8d0, ltc->num_tags - 1);
	nvkm_wr32(device, 0x17e8c8, 0x00000002);
	gf100_ltc_cbc_wait(ltc);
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
	gf100_ltc_cbc_clear(ltc, start, limit);
}

static const struct nvkm_ltc_func
gk20a_ltc = {
	.dtor = gk20a_ltc_dtor,
	.oneinit = gk20a_ltc_oneinit,
	.init = gk20a_ltc_init,
	.intr = gf100_ltc_intr,
	.cbc_clear = gk20a_ltc_cbc_clear,
	.cbc_wait = gf100_ltc_cbc_wait,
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
