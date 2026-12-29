/*
 * Copyright 2017 Red Hat Inc.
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
 */
#define nvkm_mem(p) container_of((p), struct nvkm_mem, memory)
#include "mem.h"

#include <core/memory.h>
#include <core/tegra.h>

#include <nvif/if000a.h>
#include <nvif/unpack.h>

struct nvkm_mem {
	struct nvkm_memory memory;
	enum nvkm_memory_target target;
	struct nvkm_mmu *mmu;
	u64 pages;
	struct page **mem;
	union {
		struct scatterlist *sgl;
		dma_addr_t *dma;
	};
	/*
	 * For big pages (page > PAGE_SHIFT): big[] has a node with the GPU
	 * address of each of them. Blocks that aren't physically contiguous
	 * and aligned are mapped through the Tegra IOMMU, iova[] has the
	 * addresses allocated for those.
	 */
	u8 page;
	u32 nr_big;
	struct nvkm_mm_node *big;
	struct nvkm_mm_node **iova;
};

static enum nvkm_memory_target
nvkm_mem_target(struct nvkm_memory *memory)
{
	return nvkm_mem(memory)->target;
}

static u8
nvkm_mem_page(struct nvkm_memory *memory)
{
	return nvkm_mem(memory)->page;
}

static u64
nvkm_mem_addr(struct nvkm_memory *memory)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	if (mem->pages == 1 && mem->mem)
		return mem->dma[0];
	return ~0ULL;
}

static u64
nvkm_mem_size(struct nvkm_memory *memory)
{
	return nvkm_mem(memory)->pages << PAGE_SHIFT;
}

static int
nvkm_mem_map_dma(struct nvkm_memory *memory, u64 offset, struct nvkm_vmm *vmm,
		 struct nvkm_vma *vma, void *argv, u32 argc)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	struct nvkm_vmm_map map = {
		.memory = &mem->memory,
		.offset = offset,
		.dma = mem->dma,
	};
	return nvkm_vmm_map(vmm, vma, argv, argc, &map);
}

static struct nvkm_device_tegra *
nvkm_mem_tegra_iommu(struct nvkm_mmu *mmu)
{
	struct nvkm_device *device = mmu->subdev.device;
	struct nvkm_device_tegra *tdev;

	if (!device->func->tegra || !(tdev = device->func->tegra(device)))
		return NULL;
	if (!tdev->iommu.domain || tdev->iommu.pgshift != PAGE_SHIFT)
		return NULL;
	return tdev;
}

static void
nvkm_mem_big_fini(struct nvkm_mem *mem)
{
	const u32 n = 1 << (mem->page - PAGE_SHIFT);
	struct nvkm_device_tegra *tdev;
	u32 b;

	if (mem->iova && (tdev = nvkm_mem_tegra_iommu(mem->mmu))) {
		for (b = 0; b < mem->nr_big; b++) {
			struct nvkm_mm_node *r = mem->iova[b];

			if (!r)
				continue;
			iommu_unmap(tdev->iommu.domain,
				    (unsigned long)r->offset << PAGE_SHIFT,
				    n << PAGE_SHIFT);
			mutex_lock(&tdev->iommu.mutex);
			nvkm_mm_free(&tdev->iommu.mm, &r);
			mutex_unlock(&tdev->iommu.mutex);
		}
	}
	kvfree(mem->iova);
	kvfree(mem->big);
}

static void *
nvkm_mem_dtor(struct nvkm_memory *memory)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	if (mem->big)
		nvkm_mem_big_fini(mem);
	if (mem->mem) {
		while (mem->pages--) {
			dma_unmap_page(mem->mmu->subdev.device->dev,
				       mem->dma[mem->pages], PAGE_SIZE,
				       DMA_BIDIRECTIONAL);
			__free_page(mem->mem[mem->pages]);
		}
		kvfree(mem->dma);
		kvfree(mem->mem);
	}
	return mem;
}

static const struct nvkm_memory_func
nvkm_mem_dma = {
	.dtor = nvkm_mem_dtor,
	.target = nvkm_mem_target,
	.page = nvkm_mem_page,
	.addr = nvkm_mem_addr,
	.size = nvkm_mem_size,
	.map = nvkm_mem_map_dma,
};

static int
nvkm_mem_map_sgl(struct nvkm_memory *memory, u64 offset, struct nvkm_vmm *vmm,
		 struct nvkm_vma *vma, void *argv, u32 argc)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	struct nvkm_vmm_map map = {
		.memory = &mem->memory,
		.offset = offset,
		.sgl = mem->sgl,
	};
	return nvkm_vmm_map(vmm, vma, argv, argc, &map);
}

static int
nvkm_mem_map_big(struct nvkm_memory *memory, u64 offset, struct nvkm_vmm *vmm,
		 struct nvkm_vma *vma, void *argv, u32 argc)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	struct nvkm_vmm_map map = {
		.memory = &mem->memory,
		.offset = offset,
		.mem = mem->big,
	};
	return nvkm_vmm_map(vmm, vma, argv, argc, &map);
}

static const struct nvkm_memory_func
nvkm_mem_big = {
	.dtor = nvkm_mem_dtor,
	.target = nvkm_mem_target,
	.page = nvkm_mem_page,
	.addr = nvkm_mem_addr,
	.size = nvkm_mem_size,
	.map = nvkm_mem_map_big,
};

/* Map the pages of block b to an aligned range of the IOMMU's address space */
static int
nvkm_mem_big_iommu(struct nvkm_mem *mem, u32 b)
{
	const u32 n = 1 << (mem->page - PAGE_SHIFT);
	struct nvkm_device_tegra *tdev = nvkm_mem_tegra_iommu(mem->mmu);
	struct nvkm_mm_node *r;
	u32 i;
	int ret;

	if (!tdev)
		return -ENODEV;
	if (!mem->iova) {
		mem->iova = kvcalloc(mem->nr_big, sizeof(*mem->iova), GFP_KERNEL);
		if (!mem->iova)
			return -ENOMEM;
	}

	mutex_lock(&tdev->iommu.mutex);
	ret = nvkm_mm_head(&tdev->iommu.mm, 0, 1, n, n, n, &r);
	mutex_unlock(&tdev->iommu.mutex);
	if (ret)
		return ret;

	for (i = 0; i < n; i++) {
		ret = iommu_map(tdev->iommu.domain,
				((unsigned long)r->offset + i) << PAGE_SHIFT,
				mem->dma[b * n + i], PAGE_SIZE,
				IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret) {
			if (i)
				iommu_unmap(tdev->iommu.domain,
					    (unsigned long)r->offset << PAGE_SHIFT,
					    i << PAGE_SHIFT);
			mutex_lock(&tdev->iommu.mutex);
			nvkm_mm_free(&tdev->iommu.mm, &r);
			mutex_unlock(&tdev->iommu.mutex);
			return ret;
		}
	}

	mem->iova[b] = r;
	mem->big[b].offset = r->offset | BIT(tdev->func->iommu_bit - PAGE_SHIFT);
	return 0;
}

static int
nvkm_mem_new_big(struct nvkm_mem *mem, u8 page)
{
	const u32 n = 1 << (page - PAGE_SHIFT);
	u32 b, i, viommu = 0;
	int ret;

	if (!IS_ALIGNED(mem->pages, n))
		return -EINVAL;

	mem->page = page;
	mem->nr_big = mem->pages >> (page - PAGE_SHIFT);
	mem->big = kvcalloc(mem->nr_big, sizeof(*mem->big), GFP_KERNEL);
	if (!mem->big)
		return -ENOMEM;
	mem->memory.func = &nvkm_mem_big;

	for (b = 0; b < mem->nr_big; b++) {
		const dma_addr_t *dma = &mem->dma[b * n];
		struct nvkm_mm_node *node = &mem->big[b];

		for (i = 1; i < n; i++) {
			if (dma[i] != dma[0] + i * PAGE_SIZE)
				break;
		}
		if (i == n && IS_ALIGNED(dma[0], 1ULL << page)) {
			node->offset = dma[0] >> PAGE_SHIFT;
		} else {
			ret = nvkm_mem_big_iommu(mem, b);
			if (ret)
				return ret;
			viommu++;
		}
		node->length = n;
		node->next = b + 1 < mem->nr_big ? node + 1 : NULL;
	}

	if (viommu)
		nvkm_trace(&mem->mmu->subdev,
			   "%u of %u big pages through the IOMMU\n",
			   viommu, mem->nr_big);
	return 0;
}

static const struct nvkm_memory_func
nvkm_mem_sgl = {
	.dtor = nvkm_mem_dtor,
	.target = nvkm_mem_target,
	.page = nvkm_mem_page,
	.addr = nvkm_mem_addr,
	.size = nvkm_mem_size,
	.map = nvkm_mem_map_sgl,
};

int
nvkm_mem_map_host(struct nvkm_memory *memory, void **pmap)
{
	struct nvkm_mem *mem = nvkm_mem(memory);
	if (mem->mem) {
		*pmap = vmap(mem->mem, mem->pages, VM_MAP, PAGE_KERNEL);
		return *pmap ? 0 : -EFAULT;
	}
	return -EINVAL;
}

static int
nvkm_mem_new_host(struct nvkm_mmu *mmu, int type, u8 page, u64 size,
		  void *argv, u32 argc, struct nvkm_memory **pmemory)
{
	struct device *dev = mmu->subdev.device->dev;
	union {
		struct nvif_mem_ram_vn vn;
		struct nvif_mem_ram_v0 v0;
	} *args = argv;
	int ret = -ENOSYS;
	enum nvkm_memory_target target;
	struct nvkm_mem *mem;
	gfp_t gfp = GFP_USER | __GFP_ZERO;

	if ( (mmu->type[type].type & NVKM_MEM_COHERENT) &&
	    !(mmu->type[type].type & NVKM_MEM_UNCACHED))
		target = NVKM_MEM_TARGET_HOST;
	else
		target = NVKM_MEM_TARGET_NCOH;

	if (page < PAGE_SHIFT)
		return -EINVAL;

	if (!(mem = kzalloc_obj(*mem)))
		return -ENOMEM;
	mem->target = target;
	mem->mmu = mmu;
	mem->page = PAGE_SHIFT;
	*pmemory = &mem->memory;

	if (!(ret = nvif_unpack(ret, &argv, &argc, args->v0, 0, 0, false))) {
		if (args->v0.dma) {
			nvkm_memory_ctor(&nvkm_mem_dma, &mem->memory);
			mem->dma = args->v0.dma;
		} else {
			nvkm_memory_ctor(&nvkm_mem_sgl, &mem->memory);
			mem->sgl = args->v0.sgl;
		}

		if (!IS_ALIGNED(size, PAGE_SIZE))
			return -EINVAL;
		mem->pages = size >> PAGE_SHIFT;
		if (page > PAGE_SHIFT) {
			if (!args->v0.dma)
				return -EINVAL;
			return nvkm_mem_new_big(mem, page);
		}
		return 0;
	} else
	if ( (ret = nvif_unvers(ret, &argv, &argc, args->vn))) {
		kfree(mem);
		return ret;
	}

	nvkm_memory_ctor(&nvkm_mem_dma, &mem->memory);
	if (page != PAGE_SHIFT)
		return -EINVAL;
	size = ALIGN(size, PAGE_SIZE) >> PAGE_SHIFT;

	if (!(mem->mem = kvmalloc_objs(*mem->mem, size)))
		return -ENOMEM;
	if (!(mem->dma = kvmalloc_objs(*mem->dma, size)))
		return -ENOMEM;

	if (mmu->dma_bits > 32)
		gfp |= GFP_HIGHUSER;
	else
		gfp |= GFP_DMA32;

	for (mem->pages = 0; size; size--, mem->pages++) {
		struct page *p = alloc_page(gfp);
		if (!p)
			return -ENOMEM;

		mem->dma[mem->pages] = dma_map_page(mmu->subdev.device->dev,
						    p, 0, PAGE_SIZE,
						    DMA_BIDIRECTIONAL);
		if (dma_mapping_error(dev, mem->dma[mem->pages])) {
			__free_page(p);
			return -ENOMEM;
		}

		mem->mem[mem->pages] = p;
	}

	return 0;
}

int
nvkm_mem_new_type(struct nvkm_mmu *mmu, int type, u8 page, u64 size,
		  void *argv, u32 argc, struct nvkm_memory **pmemory)
{
	struct nvkm_memory *memory = NULL;
	int ret;

	if (mmu->type[type].type & NVKM_MEM_VRAM) {
		ret = mmu->func->mem.vram(mmu, type, page, size,
					  argv, argc, &memory);
	} else {
		ret = nvkm_mem_new_host(mmu, type, page, size,
					argv, argc, &memory);
	}

	if (ret)
		nvkm_memory_unref(&memory);
	*pmemory = memory;
	return ret;
}
