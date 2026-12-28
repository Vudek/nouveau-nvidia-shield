/*
 * Copyright 2014 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs <bskeggs@redhat.com>
 */
#include "priv.h"

#include <core/memory.h>

void
nvkm_ltc_tags_clear(struct nvkm_device *device, u32 first, u32 count)
{
	struct nvkm_ltc *ltc = device->ltc;
	const u32 limit = first + count - 1;

	BUG_ON((first > limit) || (limit >= ltc->num_tags));

	mutex_lock(&ltc->mutex);
	/* Buffers with tags are only mapped while the GPU is kept on. */
	if (!WARN_ON(ltc->off)) {
		ltc->func->cbc_clear(ltc, first, limit);
		ltc->func->cbc_wait(ltc);
	}
	mutex_unlock(&ltc->mutex);
}

int
nvkm_ltc_zbc_color_get(struct nvkm_ltc *ltc, int index, const u32 color[4])
{
	memcpy(ltc->zbc_color[index], color, sizeof(ltc->zbc_color[index]));
	ltc->func->zbc_clear_color(ltc, index, color);
	return index;
}

int
nvkm_ltc_zbc_depth_get(struct nvkm_ltc *ltc, int index, const u32 depth)
{
	ltc->zbc_depth[index] = depth;
	ltc->func->zbc_clear_depth(ltc, index, depth);
	return index;
}

int
nvkm_ltc_zbc_stencil_get(struct nvkm_ltc *ltc, int index, const u32 stencil)
{
	ltc->zbc_stencil[index] = stencil;
	ltc->func->zbc_clear_stencil(ltc, index, stencil);
	return index;
}

void
nvkm_ltc_invalidate(struct nvkm_ltc *ltc)
{
	mutex_lock(&ltc->cache_lock);
	if (ltc->func->invalidate && !ltc->off)
		ltc->func->invalidate(ltc);
	mutex_unlock(&ltc->cache_lock);
}

void
nvkm_ltc_flush(struct nvkm_ltc *ltc)
{
	mutex_lock(&ltc->cache_lock);
	if (ltc->func->flush && !ltc->off)
		ltc->func->flush(ltc);
	mutex_unlock(&ltc->cache_lock);
}

static int
nvkm_ltc_drain_locked(struct nvkm_ltc *ltc)
{
	int ret;

	/* The cache was written back when it stopped. */
	if (ltc->off)
		return 0;

	ret = ltc->func->flush(ltc);
	if (!ret)
		ret = ltc->func->invalidate(ltc);
	return ret;
}

/* Exclude instance-memory operations between the two commands. */
int
nvkm_ltc_drain(struct nvkm_ltc *ltc)
{
	int ret;

	if (!ltc->func->flush || !ltc->func->invalidate)
		return -EOPNOTSUPP;

	mutex_lock(&ltc->cache_lock);
	ret = nvkm_ltc_drain_locked(ltc);
	mutex_unlock(&ltc->cache_lock);
	return ret;
}

static void
nvkm_ltc_intr(struct nvkm_subdev *subdev)
{
	struct nvkm_ltc *ltc = nvkm_ltc(subdev);
	ltc->func->intr(ltc);
}

static int
nvkm_ltc_oneinit(struct nvkm_subdev *subdev)
{
	struct nvkm_ltc *ltc = nvkm_ltc(subdev);
	return ltc->func->oneinit(ltc);
}

static int
nvkm_ltc_init(struct nvkm_subdev *subdev)
{
	struct nvkm_ltc *ltc = nvkm_ltc(subdev);
	int i;

	for (i = ltc->zbc_color_min; i <= ltc->zbc_color_max; i++)
		ltc->func->zbc_clear_color(ltc, i, ltc->zbc_color[i]);

	for (i = ltc->zbc_depth_min; i <= ltc->zbc_depth_max; i++) {
		ltc->func->zbc_clear_depth(ltc, i, ltc->zbc_depth[i]);
		if (ltc->func->zbc_clear_stencil)
			ltc->func->zbc_clear_stencil(ltc, i, ltc->zbc_stencil[i]);
	}

	ltc->func->init(ltc);

	mutex_lock(&ltc->cache_lock);
	ltc->off = false;
	mutex_unlock(&ltc->cache_lock);
	return 0;
}

static int
nvkm_ltc_fini(struct nvkm_subdev *subdev, enum nvkm_suspend_state suspend)
{
	struct nvkm_ltc *ltc = nvkm_ltc(subdev);
	int ret = 0;

	if (!subdev->device->func->tegra)
		return 0;

	/* This also runs before the first init. */
	if (subdev->use.enabled && ltc->func->fini)
		ltc->func->fini(ltc);

	mutex_lock(&ltc->cache_lock);
	if (subdev->use.enabled && ltc->func->flush && ltc->func->invalidate)
		ret = nvkm_ltc_drain_locked(ltc);
	ltc->off = true;
	mutex_unlock(&ltc->cache_lock);

	/* Stop anyway. Only a reset can help an L2 cache that hangs. */
	if (ret)
		nvkm_error(subdev, "failed to write back the L2 cache: %d\n", ret);
	return 0;
}

static void *
nvkm_ltc_dtor(struct nvkm_subdev *subdev)
{
	struct nvkm_ltc *ltc = nvkm_ltc(subdev);
	nvkm_memory_unref(&ltc->tag_ram);
	if (ltc->func->dtor)
		ltc->func->dtor(ltc);
	mutex_destroy(&ltc->mutex);
	return ltc;
}

static const struct nvkm_subdev_func
nvkm_ltc = {
	.dtor = nvkm_ltc_dtor,
	.oneinit = nvkm_ltc_oneinit,
	.init = nvkm_ltc_init,
	.fini = nvkm_ltc_fini,
	.intr = nvkm_ltc_intr,
};

int
nvkm_ltc_new_(const struct nvkm_ltc_func *func, struct nvkm_device *device,
	      enum nvkm_subdev_type type, int inst, struct nvkm_ltc **pltc)
{
	struct nvkm_ltc *ltc;

	if (!(ltc = *pltc = kzalloc_obj(*ltc)))
		return -ENOMEM;

	nvkm_subdev_ctor(&nvkm_ltc, device, type, inst, &ltc->subdev);
	ltc->func = func;
	mutex_init(&ltc->mutex);
	mutex_init(&ltc->cache_lock);
	ltc->zbc_color_min = 1; /* reserve 0 for disabled */
	ltc->zbc_color_max = min(func->zbc_color, NVKM_LTC_MAX_ZBC_COLOR_CNT) - 1;
	ltc->zbc_depth_min = 1; /* reserve 0 for disabled */
	ltc->zbc_depth_max = min(func->zbc_depth, NVKM_LTC_MAX_ZBC_DEPTH_CNT) - 1;
	return 0;
}
