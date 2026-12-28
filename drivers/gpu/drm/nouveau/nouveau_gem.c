/*
 * Copyright (C) 2008 Ben Skeggs.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER(S) AND/OR ITS SUPPLIERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include <drm/drm_gem_ttm_helper.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>

#include "nouveau_drv.h"
#include "nouveau_dma.h"
#include "nouveau_fence.h"
#include "nouveau_abi16.h"

#include "nouveau_ttm.h"
#include "nouveau_gem.h"
#include "nouveau_mem.h"
#include "nouveau_vmm.h"

#include <nvif/class.h>
#include <nvif/push206e.h>

/*
 * Pages first to first + count - 1 of the BO may be written through a
 * userspace mapping. Reserved.
 */
static void nouveau_bo_mark_dirty(struct nouveau_bo *nvbo, unsigned long first,
				  unsigned long count)
{
	struct nouveau_drm *drm = nouveau_bdev(nvbo->bo.bdev);
	struct drm_vma_offset_node *node = &nvbo->bo.base.vma_node;
	unsigned long pages = drm_vma_node_size(node);
	unsigned long last;

	/* No cache to clean: don't revoke the mappings for nothing */
	if (nvbo->force_coherent || !dma_dev_need_sync(drm->dev->dev))
		return;

	if (!pages || first >= pages || !count)
		return;
	count = min_t(unsigned long, count, pages - first);
	if (!count)
		return;
	last = first + count - 1;

	if (!nvbo->cpu_dirty) {
		nvbo->dirty_first = first;
		nvbo->dirty_last = last;
		nvbo->cpu_dirty = true;
	} else {
		nvbo->dirty_first = min(nvbo->dirty_first, first);
		nvbo->dirty_last = max(nvbo->dirty_last, last);
	}
}

static vm_fault_t nouveau_ttm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct ttm_buffer_object *bo = vma->vm_private_data;
	pgprot_t prot;
	vm_fault_t ret;
	int idx;

	ret = ttm_bo_vm_reserve(bo, vmf);
	if (ret)
		return ret;

	prot = vm_get_page_prot(vma->vm_flags);
	if (!drm_dev_enter(bo->base.dev, &idx)) {
		ret = ttm_bo_vm_dummy_page(vmf, prot);
		goto error_unlock;
	}

	ret = nouveau_ttm_fault_reserve_notify(bo);
	if (ret) {
		drm_dev_exit(idx);
		goto error_unlock;
	}

	/*
	 * ttm_bo_vm_fault_reserved() maps this page and up to the next ones.
	 * After the notify, which can validate the BO and so consume a mark.
	 * Read faults get a read-only PTE and do not dirty the BO; a later CPU
	 * write faults again and pfn_mkwrite marks the dirty page and upgrades
	 * the PTE. This keeps readback staging pages clean across GPU writes.
	 */
	if (vmf->flags & FAULT_FLAG_WRITE)
		nouveau_bo_mark_dirty(nouveau_bo(bo),
				      vmf->pgoff -
				      drm_vma_node_start(&bo->base.vma_node),
				      TTM_BO_VM_NUM_PREFAULT);
	nouveau_bo_del_io_reserve_lru(bo);
	prot = vm_get_page_prot(vma->vm_flags);
	if (!(vmf->flags & FAULT_FLAG_WRITE)) {
#ifdef CONFIG_ARM
		prot = __pgprot_modify(prot, L_PTE_RDONLY, L_PTE_RDONLY);
#else
		prot = pgprot_modify(prot, PAGE_READONLY);
#endif
	}
	ret = ttm_bo_vm_fault_reserved(vmf, prot, TTM_BO_VM_NUM_PREFAULT);
	nouveau_bo_add_io_reserve_lru(bo);
	drm_dev_exit(idx);
	if (ret == VM_FAULT_RETRY && !(vmf->flags & FAULT_FLAG_RETRY_NOWAIT))
		return ret;

error_unlock:
	dma_resv_unlock(bo->base.resv);
	return ret;
}

static vm_fault_t
nouveau_ttm_pfn_mkwrite(struct vm_fault *vmf)
{
	struct ttm_buffer_object *bo = vmf->vma->vm_private_data;
	unsigned int save_flags = vmf->flags;
	vm_fault_t ret;

	/*
	 * mkwrite() does not handle VM_FAULT_RETRY; reserve without the
	 * retry path, as vmwgfx does for TTM pfn_mkwrite.
	 */
	vmf->flags &= ~FAULT_FLAG_ALLOW_RETRY;
	ret = ttm_bo_vm_reserve(bo, vmf);
	vmf->flags = save_flags;
	if (ret)
		return ret;

	nouveau_bo_mark_dirty(nouveau_bo(bo),
			      vmf->pgoff -
			      drm_vma_node_start(&bo->base.vma_node), 1);
	dma_resv_unlock(bo->base.resv);
	return 0;
}

static int nouveau_ttm_vm_access(struct vm_area_struct *vma, unsigned long addr,
				 void *buf, int len, int write)
{
	struct ttm_buffer_object *bo = vma->vm_private_data;
	int ret, idx;

	/* A debugger does not need a page table entry to get here. */
	if (!drm_dev_enter(bo->base.dev, &idx))
		return -EIO;

	/*
	 * ttm_bo_vm_access() writes under a reservation of its own, which a
	 * validation could take between a mark and the write: mark the BO as
	 * needing a full sync on its next validation instead
	 */
	if (write) {
		ret = ttm_bo_reserve(bo, true, false, NULL);
		if (ret)
			goto exit;
		nouveau_bo(bo)->sync_pending = true;
		ttm_bo_unreserve(bo);
	}

	ret = ttm_bo_vm_access(vma, addr, buf, len, write);
exit:
	drm_dev_exit(idx);
	return ret;
}

static int
nouveau_ttm_mprotect(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end, unsigned long newflags)
{
	struct ttm_buffer_object *bo = vma->vm_private_data;
	struct drm_vma_offset_node *node = &bo->base.vma_node;
	unsigned long pages = drm_vma_node_size(node);
	unsigned long node_start = drm_vma_node_start(node);
	unsigned long first;

	if (!(newflags & VM_WRITE) || (vma->vm_flags & VM_WRITE))
		return 0;

	/* mprotect can make existing read-only PTEs writable without a
	 * pfn_mkwrite fault. Zap just this BO range so the next access
	 * refaults and goes through fault/pfn_mkwrite dirty tracking.
	 */
	if (!pages || start < vma->vm_start || end > vma->vm_end)
		return 0;
	first = vma->vm_pgoff - node_start +
		((start - vma->vm_start) >> PAGE_SHIFT);
	if (first >= pages)
		return 0;
	pages = min(pages - first, (end - start) >> PAGE_SHIFT);
	if (pages)
		unmap_mapping_pages(bo->bdev->dev_mapping, node_start + first,
				    pages, true);
	return 0;
}

/* The device to keep powered while the CPU maps this buffer, or NULL. */
static struct device *
nouveau_gem_mmap_dev(struct ttm_buffer_object *bo)
{
	return nouveau_bo(bo)->kind ? nouveau_bdev(bo->bdev)->rpm_dev : NULL;
}

static void nouveau_ttm_vm_open(struct vm_area_struct *vma)
{
	struct device *dev = nouveau_gem_mmap_dev(vma->vm_private_data);

	/* The mapping that is copied or split holds a reference. */
	if (dev)
		pm_runtime_get_noresume(dev);
	ttm_bo_vm_open(vma);
}

static void nouveau_ttm_vm_close(struct vm_area_struct *vma)
{
	struct device *dev = nouveau_gem_mmap_dev(vma->vm_private_data);

	ttm_bo_vm_close(vma);
	if (dev)
		pm_runtime_put_autosuspend(dev);
}

static const struct vm_operations_struct nouveau_ttm_vm_ops = {
	.fault = nouveau_ttm_fault,
	.pfn_mkwrite = nouveau_ttm_pfn_mkwrite,
	.mprotect = nouveau_ttm_mprotect,
	.open = nouveau_ttm_vm_open,
	.close = nouveau_ttm_vm_close,
	.access = nouveau_ttm_vm_access
};

static void
nouveau_gem_user_pin_work(struct work_struct *work)
{
	struct nouveau_bo *nvbo = container_of(work, struct nouveau_bo, user_pin_work);
	struct dma_resv *resv = nvbo->bo.base.resv;

	/* Do not hold the shared UVMM reservation while waiting: VM_BIND work
	 * may need that lock in order to signal its fence. Recheck under lock.
	 * A hung GPU retains the bounded charge rather than freeing live pages.
	 */
	for (;;) {
		dma_resv_wait_timeout(resv, DMA_RESV_USAGE_BOOKKEEP, false,
				      MAX_SCHEDULE_TIMEOUT);
		dma_resv_lock(resv, NULL);
		if (dma_resv_test_signaled(resv, DMA_RESV_USAGE_BOOKKEEP))
			break;
		dma_resv_unlock(resv);
	}
	nouveau_bo_user_pin_release_locked(nvbo);
	dma_resv_unlock(resv);
	nouveau_gem_object_del(&nvbo->bo.base);
}

void
nouveau_gem_object_del(struct drm_gem_object *gem)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct nouveau_drm *drm = nouveau_bdev(nvbo->bo.bdev);
	struct device *dev = drm->dev->dev;
	int ret, idx;

	/* Unmapping needs the GPU, so leak the buffer like the client. */
	if (!drm_dev_enter(drm->dev, &idx))
		return;

	/* TTM's release path warns about pins and may clear them before its
	 * delayed deletion. Retire our pin first, without blocking GEM_CLOSE.
	 * The TTM reference and nvbo->r_obj keep BO/reservation alive. Use the
	 * TTM queue so device teardown drains this work before driver removal.
	 */
	if (nvbo->user_pin) {
		INIT_WORK(&nvbo->user_pin_work, nouveau_gem_user_pin_work);
		queue_work(nvbo->bo.bdev->wq, &nvbo->user_pin_work);
		goto exit;
	}

	ret = pm_runtime_get_sync(dev);
	if (WARN_ON(ret < 0 && ret != -EACCES)) {
		pm_runtime_put_autosuspend(dev);
		goto exit;
	}

	ttm_bo_fini(&nvbo->bo);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
exit:
	drm_dev_exit(idx);
}

int
nouveau_gem_object_open(struct drm_gem_object *gem, struct drm_file *file_priv)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct nouveau_drm *drm = nouveau_bdev(nvbo->bo.bdev);
	struct device *dev = drm->dev->dev;
	struct nouveau_uvmm *uvmm = nouveau_cli_uvmm(cli);
	struct nouveau_vmm *vmm = nouveau_cli_vmm(cli);
	struct nouveau_vma *vma;
	int ret, idx;

	if (vmm->vmm.object.oclass < NVIF_CLASS_VMM_NV50)
		return 0;

	if (nvbo->no_share && uvmm &&
	    drm_gpuvm_resv(&uvmm->base) != nvbo->bo.base.resv)
		return -EPERM;

	if (!drm_dev_enter(drm->dev, &idx))
		return -ENODEV;
	/* VM_BIND always maps it volatile, so the other mappings have to be too */
	if (uvmm) {
		ret = nouveau_bo_l2_off(nvbo);
		if (ret)
			goto exit;
	}

	ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
	if (ret)
		goto exit;

	ret = pm_runtime_get_sync(dev);
	if (ret < 0 && ret != -EACCES) {
		pm_runtime_put_autosuspend(dev);
		goto out;
	}

	/* only create a VMA on binding */
	if (!nouveau_cli_uvmm(cli))
		ret = nouveau_vma_new(nvbo, vmm, &vma);
	else
		ret = 0;
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
out:
	ttm_bo_unreserve(&nvbo->bo);
exit:
	drm_dev_exit(idx);
	return ret;
}

struct nouveau_gem_object_unmap {
	struct nouveau_cli_work work;
	struct nouveau_vma *vma;
};

static void
nouveau_gem_object_delete(struct nouveau_vma *vma)
{
	nouveau_fence_unref(&vma->fence);
	nouveau_vma_del(&vma);
}

static void
nouveau_gem_object_delete_work(struct nouveau_cli_work *w)
{
	struct nouveau_gem_object_unmap *work =
		container_of(w, typeof(*work), work);
	nouveau_gem_object_delete(work->vma);
	kfree(work);
}

static void
nouveau_gem_object_unmap(struct nouveau_bo *nvbo, struct nouveau_vma *vma)
{
	struct dma_fence *fence = vma->fence ? &vma->fence->base : NULL;
	struct nouveau_gem_object_unmap *work;

	list_del_init(&vma->head);

	if (!fence) {
		nouveau_gem_object_delete(vma);
		return;
	}

	if (!(work = kmalloc_obj(*work))) {
		WARN_ON(dma_fence_wait_timeout(fence, false, 2 * HZ) <= 0);
		nouveau_gem_object_delete(vma);
		return;
	}

	work->work.func = nouveau_gem_object_delete_work;
	work->vma = vma;
	nouveau_cli_work_queue(vma->vmm->cli, fence, &work->work);
}

void
nouveau_gem_object_close(struct drm_gem_object *gem, struct drm_file *file_priv)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct nouveau_drm *drm = nouveau_bdev(nvbo->bo.bdev);
	struct device *dev = drm->dev->dev;
	struct nouveau_vmm *vmm = nouveau_cli_vmm(cli);
	struct nouveau_vma *vma;
	int ret, idx;

	if (vmm->vmm.object.oclass < NVIF_CLASS_VMM_NV50)
		return;

	if (nouveau_cli_uvmm(cli))
		return;

	if (!drm_dev_enter(drm->dev, &idx))
		return;

	ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
	if (ret)
		goto exit;

	vma = nouveau_vma_find(nvbo, vmm);
	if (vma) {
		if (--vma->refs == 0) {
			ret = pm_runtime_get_sync(dev);
			if (!WARN_ON(ret < 0 && ret != -EACCES)) {
				nouveau_gem_object_unmap(nvbo, vma);
				pm_runtime_mark_last_busy(dev);
			}
			pm_runtime_put_autosuspend(dev);
		}
	}
	ttm_bo_unreserve(&nvbo->bo);
exit:
	drm_dev_exit(idx);
}

/*
 * On Tegra only importers of the dma-buf vmap it, and nouveau_bo_l2_off() was
 * done when it was exported.
 */
static int
nouveau_gem_object_vmap(struct drm_gem_object *gem, struct iosys_map *map)
{
	int ret = drm_gem_ttm_vmap(gem, map);

	if (!ret) {
		struct nouveau_bo *nvbo = nouveau_gem_object(gem);

		nvbo->cpu_kmapped = true;
		nvbo->vmap_count++;
	}
	return ret;
}

static void
nouveau_gem_object_vunmap(struct drm_gem_object *gem, struct iosys_map *map)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);

	drm_gem_ttm_vunmap(gem, map);

	if (!--nvbo->vmap_count)
		nvbo->cpu_kmapped = nvbo->kmap_persistent;
	/* What was written through it may still be in the caches */
	nvbo->sync_pending = true;
}

static int
nouveau_gem_object_mmap(struct drm_gem_object *gem, struct vm_area_struct *vma)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct device *dev = nouveau_gem_mmap_dev(&nvbo->bo);
	int ret;

	if (dev) {
		ret = pm_runtime_get_sync(dev);
		if (ret < 0 && ret != -EACCES)
			goto put;
	}

	ret = nouveau_bo_l2_off(nvbo) ?: drm_gem_ttm_mmap(gem, vma);
	if (!ret)
		return 0;
put:
	if (dev)
		pm_runtime_put_autosuspend(dev);
	return ret;
}

const struct drm_gem_object_funcs nouveau_gem_object_funcs = {
	.free = nouveau_gem_object_del,
	.open = nouveau_gem_object_open,
	.close = nouveau_gem_object_close,
	.export = nouveau_gem_prime_export,
	.pin = nouveau_gem_prime_pin,
	.unpin = nouveau_gem_prime_unpin,
	.get_sg_table = nouveau_gem_prime_get_sg_table,
	.vmap = nouveau_gem_object_vmap,
	.vunmap = nouveau_gem_object_vunmap,
	.mmap = nouveau_gem_object_mmap,
	.vm_ops = &nouveau_ttm_vm_ops,
};

/*
 * Tegra has no VRAM. Buffers that userspace requests there are in system memory,
 * and because userspace fills them with GPU copies instead of writing to them
 * through a mapping, the GPU's L2 may cache them. nouveau_bo_l2_off() still makes
 * them volatile if they are mapped or exported.
 */
static bool
nouveau_gem_vram_is_gart(struct nouveau_drm *drm)
{
	return drm->client.device.info.platform == NV_DEVICE_INFO_V0_SOC &&
	       !drm->client.device.info.ram_size;
}

static uint32_t
nouveau_gem_vram_to_gart(uint32_t domains)
{
	if (domains & NOUVEAU_GEM_DOMAIN_VRAM) {
		domains &= ~NOUVEAU_GEM_DOMAIN_VRAM;
		domains |= NOUVEAU_GEM_DOMAIN_GART;
	}
	return domains;
}

int
nouveau_gem_new(struct nouveau_cli *cli, u64 size, int align, uint32_t domain,
		uint32_t tile_mode, uint32_t tile_flags,
		struct nouveau_bo **pnvbo)
{
	struct nouveau_drm *drm = cli->drm;
	struct nouveau_uvmm *uvmm = nouveau_cli_uvmm(cli);
	struct dma_resv *resv = NULL;
	struct nouveau_bo *nvbo;
	bool l2_ok = false;
	int ret;

	if (domain & NOUVEAU_GEM_DOMAIN_NO_SHARE) {
		if (unlikely(!uvmm))
			return -EINVAL;

		resv = drm_gpuvm_resv(&uvmm->base);
	}

	if (!(domain & (NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART)))
		domain |= NOUVEAU_GEM_DOMAIN_CPU;

	if ((domain & NOUVEAU_GEM_DOMAIN_VRAM) && nouveau_gem_vram_is_gart(drm)) {
		/*
		 * Without the L2, userspace would upload through GPU copies
		 * for nothing.
		 */
		if (!nouveau_bo_l2_allowed(cli))
			return -ENOMEM;

		domain = nouveau_gem_vram_to_gart(domain);
		l2_ok = true;
	}

	nvbo = nouveau_bo_alloc(cli, &size, &align, domain, tile_mode,
				tile_flags, false);
	if (IS_ERR(nvbo))
		return PTR_ERR(nvbo);
	nvbo->l2_ok |= l2_ok;

	nvbo->bo.base.funcs = &nouveau_gem_object_funcs;
	nvbo->no_share = domain & NOUVEAU_GEM_DOMAIN_NO_SHARE;

	/* Initialize the embedded gem-object. We return a single gem-reference
	 * to the caller, instead of a normal nouveau_bo ttm reference. */
	ret = drm_gem_object_init(drm->dev, &nvbo->bo.base, size);
	if (ret) {
		drm_gem_object_release(&nvbo->bo.base);
		kfree(nvbo);
		return ret;
	}

	if (resv)
		dma_resv_lock(resv, NULL);

	ret = nouveau_bo_init(nvbo, size, align, domain, NULL, resv);

	if (resv)
		dma_resv_unlock(resv);

	if (ret)
		return ret;

	/* we restrict allowed domains on nv50+ to only the types
	 * that were requested at creation time.  not possibly on
	 * earlier chips without busting the ABI.
	 */
	nvbo->valid_domains = NOUVEAU_GEM_DOMAIN_VRAM |
			      NOUVEAU_GEM_DOMAIN_GART;
	if (drm->client.device.info.family >= NV_DEVICE_INFO_V0_TESLA)
		nvbo->valid_domains &= domain;

	if (nvbo->no_share) {
		nvbo->r_obj = drm_gpuvm_resv_obj(&uvmm->base);
		drm_gem_object_get(nvbo->r_obj);
	}

	*pnvbo = nvbo;
	return 0;
}

static int
nouveau_gem_info(struct drm_file *file_priv, struct drm_gem_object *gem,
		 struct drm_nouveau_gem_info *rep)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct nouveau_vmm *vmm = nouveau_cli_vmm(cli);
	struct nouveau_vma *vma;

	if (is_power_of_2(nvbo->valid_domains))
		rep->domain = nvbo->valid_domains;
	else if (nvbo->bo.resource->mem_type == TTM_PL_TT)
		rep->domain = NOUVEAU_GEM_DOMAIN_GART;
	else
		rep->domain = NOUVEAU_GEM_DOMAIN_VRAM;
	rep->offset = nvbo->offset;
	if (vmm->vmm.object.oclass >= NVIF_CLASS_VMM_NV50 &&
	    !nouveau_cli_uvmm(cli)) {
		int ret;

		ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
		if (ret)
			return ret;

		vma = nouveau_vma_find(nvbo, vmm);
		if (!vma) {
			ttm_bo_unreserve(&nvbo->bo);
			return -EINVAL;
		}

		rep->offset = vma->addr;
		ttm_bo_unreserve(&nvbo->bo);
	} else
		rep->offset = 0;

	rep->size = nvbo->bo.base.size;
	rep->map_handle = drm_vma_node_offset_addr(&nvbo->bo.base.vma_node);
	rep->tile_mode = nvbo->mode;
	rep->tile_flags = nvbo->contig ? 0 : NOUVEAU_GEM_TILE_NONCONTIG;
	if (cli->device.info.family >= NV_DEVICE_INFO_V0_FERMI)
		rep->tile_flags |= nvbo->kind << 8;
	else
	if (cli->device.info.family >= NV_DEVICE_INFO_V0_TESLA)
		rep->tile_flags |= nvbo->kind << 8 | nvbo->comp << 16;
	else
		rep->tile_flags |= nvbo->zeta;
	return 0;
}

int
nouveau_gem_ioctl_new(struct drm_device *dev, void *data,
		      struct drm_file *file_priv)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	struct drm_nouveau_gem_new *req = data;
	struct nouveau_bo *nvbo = NULL;
	int ret = 0;

	/* If uvmm wasn't initialized until now disable it completely to prevent
	 * userspace from mixing up UAPIs.
	 */
	nouveau_cli_disable_uvmm_noinit(cli);

	ret = nouveau_gem_new(cli, req->info.size, req->align,
			      req->info.domain, req->info.tile_mode,
			      req->info.tile_flags, &nvbo);
	if (ret)
		return ret;

	ret = drm_gem_handle_create(file_priv, &nvbo->bo.base,
				    &req->info.handle);
	if (ret == 0) {
		ret = nouveau_gem_info(file_priv, &nvbo->bo.base, &req->info);
		if (ret)
			drm_gem_handle_delete(file_priv, req->info.handle);
	}

	/* drop reference from allocate - handle holds it now */
	drm_gem_object_put(&nvbo->bo.base);
	return ret;
}

static int
nouveau_gem_set_domain(struct drm_gem_object *gem, uint32_t read_domains,
		       uint32_t write_domains, uint32_t valid_domains)
{
	struct nouveau_bo *nvbo = nouveau_gem_object(gem);
	struct ttm_buffer_object *bo = &nvbo->bo;
	uint32_t domains = write_domains ? write_domains : read_domains;
	uint32_t pref_domains = 0;

	if (nouveau_gem_vram_is_gart(nouveau_bdev(bo->bdev))) {
		domains = nouveau_gem_vram_to_gart(domains);
		valid_domains = nouveau_gem_vram_to_gart(valid_domains);
	}

	domains &= valid_domains & nvbo->valid_domains;
	if (!domains)
		return -EINVAL;

	valid_domains &= ~(NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART);

	if ((domains & NOUVEAU_GEM_DOMAIN_VRAM) &&
	    bo->resource->mem_type == TTM_PL_VRAM)
		pref_domains |= NOUVEAU_GEM_DOMAIN_VRAM;

	else if ((domains & NOUVEAU_GEM_DOMAIN_GART) &&
		 bo->resource->mem_type == TTM_PL_TT)
		pref_domains |= NOUVEAU_GEM_DOMAIN_GART;

	else if (domains & NOUVEAU_GEM_DOMAIN_VRAM)
		pref_domains |= NOUVEAU_GEM_DOMAIN_VRAM;

	else
		pref_domains |= NOUVEAU_GEM_DOMAIN_GART;

	nouveau_bo_placement_set(nvbo, pref_domains, valid_domains);

	return 0;
}

struct validate_op {
	struct list_head list;
	struct ww_acquire_ctx ticket;
};

static void
validate_fini_no_ticket(struct validate_op *op, struct nouveau_channel *chan,
			struct nouveau_fence *fence,
			struct drm_nouveau_gem_pushbuf_bo *pbbo)
{
	struct nouveau_bo *nvbo;
	struct drm_nouveau_gem_pushbuf_bo *b;

	while (!list_empty(&op->list)) {
		nvbo = list_entry(op->list.next, struct nouveau_bo, entry);
		b = &pbbo[nvbo->pbbo_index];

		if (likely(fence)) {
			nouveau_bo_fence(nvbo, fence, !!b->write_domains);

			if (chan->vmm->vmm.object.oclass >= NVIF_CLASS_VMM_NV50) {
				struct nouveau_vma *vma =
					(void *)(unsigned long)b->user_priv;
				nouveau_fence_unref(&vma->fence);
				dma_fence_get(&fence->base);
				vma->fence = fence;
			}
		}

		if (unlikely(nvbo->validate_mapped)) {
			ttm_bo_kunmap(&nvbo->kmap);
			nouveau_bo_sync_for_device(nvbo);
			nvbo->sync_pending = false;
			nvbo->cpu_kmapped = nvbo->kmap_persistent ||
					    nvbo->vmap_count;
			nvbo->validate_mapped = false;
		}

		list_del(&nvbo->entry);
		nvbo->reserved_by = NULL;
		ttm_bo_unreserve(&nvbo->bo);
		drm_gem_object_put(&nvbo->bo.base);
	}
}

static void
validate_fini(struct validate_op *op, struct nouveau_channel *chan,
	      struct nouveau_fence *fence,
	      struct drm_nouveau_gem_pushbuf_bo *pbbo)
{
	validate_fini_no_ticket(op, chan, fence, pbbo);
	ww_acquire_fini(&op->ticket);
}

static int
validate_init(struct nouveau_channel *chan, struct drm_file *file_priv,
	      struct drm_nouveau_gem_pushbuf_bo *pbbo,
	      int nr_buffers, struct validate_op *op)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	int trycnt = 0;
	int ret = -EINVAL, i;
	struct nouveau_bo *res_bo = NULL;
	LIST_HEAD(gart_list);
	LIST_HEAD(vram_list);
	LIST_HEAD(both_list);

	ww_acquire_init(&op->ticket, &reservation_ww_class);
retry:
	if (++trycnt > 100000) {
		NV_PRINTK(err, cli, "%s failed and gave up.\n", __func__);
		return -EINVAL;
	}

	for (i = 0; i < nr_buffers; i++) {
		struct drm_nouveau_gem_pushbuf_bo *b = &pbbo[i];
		struct drm_gem_object *gem;
		struct nouveau_bo *nvbo;

		gem = drm_gem_object_lookup(file_priv, b->handle);
		if (!gem) {
			NV_PRINTK(err, cli, "Unknown handle 0x%08x\n", b->handle);
			ret = -ENOENT;
			break;
		}
		nvbo = nouveau_gem_object(gem);
		if (nvbo == res_bo) {
			res_bo = NULL;
			drm_gem_object_put(gem);
			continue;
		}

		if (nvbo->reserved_by && nvbo->reserved_by == file_priv) {
			NV_PRINTK(err, cli, "multiple instances of buffer %d on "
				      "validation list\n", b->handle);
			drm_gem_object_put(gem);
			ret = -EINVAL;
			break;
		}

		ret = ttm_bo_reserve(&nvbo->bo, true, false, &op->ticket);
		if (ret) {
			list_splice_tail_init(&vram_list, &op->list);
			list_splice_tail_init(&gart_list, &op->list);
			list_splice_tail_init(&both_list, &op->list);
			validate_fini_no_ticket(op, chan, NULL, NULL);
			if (unlikely(ret == -EDEADLK)) {
				ret = ttm_bo_reserve_slowpath(&nvbo->bo, true,
							      &op->ticket);
				if (!ret)
					res_bo = nvbo;
			}
			if (unlikely(ret)) {
				if (ret != -ERESTARTSYS)
					NV_PRINTK(err, cli, "fail reserve\n");
				drm_gem_object_put(gem);
				break;
			}
		}

		if (chan->vmm->vmm.object.oclass >= NVIF_CLASS_VMM_NV50) {
			struct nouveau_vmm *vmm = chan->vmm;
			struct nouveau_vma *vma = nouveau_vma_find(nvbo, vmm);
			if (!vma) {
				NV_PRINTK(err, cli, "vma not found!\n");
				drm_gem_object_put(gem);
				ret = -EINVAL;
				break;
			}

			b->user_priv = (uint64_t)(unsigned long)vma;
		} else {
			b->user_priv = (uint64_t)(unsigned long)nvbo;
		}

		nvbo->reserved_by = file_priv;
		nvbo->pbbo_index = i;
		if ((b->valid_domains & NOUVEAU_GEM_DOMAIN_VRAM) &&
		    (b->valid_domains & NOUVEAU_GEM_DOMAIN_GART))
			list_add_tail(&nvbo->entry, &both_list);
		else
		if (b->valid_domains & NOUVEAU_GEM_DOMAIN_VRAM)
			list_add_tail(&nvbo->entry, &vram_list);
		else
		if (b->valid_domains & NOUVEAU_GEM_DOMAIN_GART)
			list_add_tail(&nvbo->entry, &gart_list);
		else {
			NV_PRINTK(err, cli, "invalid valid domains: 0x%08x\n",
				 b->valid_domains);
			list_add_tail(&nvbo->entry, &both_list);
			ret = -EINVAL;
			break;
		}
		if (nvbo == res_bo)
			goto retry;
	}

	ww_acquire_done(&op->ticket);
	list_splice_tail(&vram_list, &op->list);
	list_splice_tail(&gart_list, &op->list);
	list_splice_tail(&both_list, &op->list);
	if (ret)
		validate_fini(op, chan, NULL, NULL);
	return ret;

}

static int
validate_list(struct nouveau_channel *chan,
	      struct list_head *list, struct drm_nouveau_gem_pushbuf_bo *pbbo)
{
	struct nouveau_cli *cli = chan->cli;
	struct nouveau_drm *drm = cli->drm;
	struct nouveau_bo *nvbo;
	int ret, relocs = 0;

	list_for_each_entry(nvbo, list, entry) {
		struct drm_nouveau_gem_pushbuf_bo *b = &pbbo[nvbo->pbbo_index];

		ret = nouveau_gem_set_domain(&nvbo->bo.base, b->read_domains,
					     b->write_domains,
					     b->valid_domains);
		if (unlikely(ret)) {
			NV_PRINTK(err, cli, "fail set_domain\n");
			return ret;
		}

		if (b->write_domains)
			nvbo->gpu_wrote = true;

		if (b->write_domains && !b->read_domains)
			ret = nouveau_bo_validate_write_only(nvbo, true, false);
		else
			ret = nouveau_bo_validate(nvbo, true, false);
		if (unlikely(ret)) {
			if (ret != -ERESTARTSYS)
				NV_PRINTK(err, cli, "fail ttm_validate\n");
			return ret;
		}

		ret = nouveau_fence_sync(nvbo, chan, !!b->write_domains, true);
		if (unlikely(ret)) {
			if (ret != -ERESTARTSYS)
				NV_PRINTK(err, cli, "fail post-validate sync\n");
			return ret;
		}

		if (drm->client.device.info.family < NV_DEVICE_INFO_V0_TESLA) {
			if (nvbo->offset == b->presumed.offset &&
			    ((nvbo->bo.resource->mem_type == TTM_PL_VRAM &&
			      b->presumed.domain & NOUVEAU_GEM_DOMAIN_VRAM) ||
			     (nvbo->bo.resource->mem_type == TTM_PL_TT &&
			      b->presumed.domain & NOUVEAU_GEM_DOMAIN_GART)))
				continue;

			if (nvbo->bo.resource->mem_type == TTM_PL_TT)
				b->presumed.domain = NOUVEAU_GEM_DOMAIN_GART;
			else
				b->presumed.domain = NOUVEAU_GEM_DOMAIN_VRAM;
			b->presumed.offset = nvbo->offset;
			b->presumed.valid = 0;
			relocs++;
		}
	}

	return relocs;
}

static int
nouveau_gem_pushbuf_validate(struct nouveau_channel *chan,
			     struct drm_file *file_priv,
			     struct drm_nouveau_gem_pushbuf_bo *pbbo,
			     int nr_buffers,
			     struct validate_op *op, bool *apply_relocs)
{
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	int ret;

	INIT_LIST_HEAD(&op->list);

	if (nr_buffers == 0)
		return 0;

	ret = validate_init(chan, file_priv, pbbo, nr_buffers, op);
	if (unlikely(ret)) {
		if (ret != -ERESTARTSYS)
			NV_PRINTK(err, cli, "validate_init\n");
		return ret;
	}

	ret = validate_list(chan, &op->list, pbbo);
	if (unlikely(ret < 0)) {
		if (ret != -ERESTARTSYS)
			NV_PRINTK(err, cli, "validating bo list\n");
		validate_fini(op, chan, NULL, NULL);
		return ret;
	} else if (ret > 0) {
		*apply_relocs = true;
	}

	return 0;
}

static int
nouveau_gem_pushbuf_reloc_apply(struct nouveau_cli *cli,
				struct drm_nouveau_gem_pushbuf *req,
				struct drm_nouveau_gem_pushbuf_reloc *reloc,
				struct drm_nouveau_gem_pushbuf_bo *bo)
{
	int ret = 0;
	unsigned i;

	for (i = 0; i < req->nr_relocs; i++) {
		struct drm_nouveau_gem_pushbuf_reloc *r = &reloc[i];
		struct drm_nouveau_gem_pushbuf_bo *b;
		struct nouveau_bo *nvbo;
		uint32_t data;
		long lret;

		if (unlikely(r->bo_index >= req->nr_buffers)) {
			NV_PRINTK(err, cli, "reloc bo index invalid\n");
			ret = -EINVAL;
			break;
		}

		b = &bo[r->bo_index];
		if (b->presumed.valid)
			continue;

		if (unlikely(r->reloc_bo_index >= req->nr_buffers)) {
			NV_PRINTK(err, cli, "reloc container bo index invalid\n");
			ret = -EINVAL;
			break;
		}
		nvbo = (void *)(unsigned long)bo[r->reloc_bo_index].user_priv;

		if (unlikely((u64)r->reloc_bo_offset + 4 >
			     nvbo->bo.base.size)) {
			NV_PRINTK(err, cli, "reloc outside of bo\n");
			ret = -EINVAL;
			break;
		}

		if (!nvbo->kmap.virtual) {
			ret = ttm_bo_kmap(&nvbo->bo, 0, PFN_UP(nvbo->bo.base.size),
					  &nvbo->kmap);
			if (ret) {
				NV_PRINTK(err, cli, "failed kmap for reloc\n");
				break;
			}
			nvbo->validate_mapped = true;
			nvbo->cpu_kmapped = true;
		}

		if (r->flags & NOUVEAU_GEM_RELOC_LOW)
			data = b->presumed.offset + r->data;
		else
		if (r->flags & NOUVEAU_GEM_RELOC_HIGH)
			data = (b->presumed.offset + r->data) >> 32;
		else
			data = r->data;

		if (r->flags & NOUVEAU_GEM_RELOC_OR) {
			if (b->presumed.domain == NOUVEAU_GEM_DOMAIN_GART)
				data |= r->tor;
			else
				data |= r->vor;
		}

		lret = dma_resv_wait_timeout(nvbo->bo.base.resv,
					     DMA_RESV_USAGE_BOOKKEEP,
					     false, 15 * HZ);
		if (!lret)
			ret = -EBUSY;
		else if (lret > 0)
			ret = 0;
		else
			ret = lret;

		if (ret) {
			NV_PRINTK(err, cli, "reloc wait_idle failed: %d\n",
				  ret);
			break;
		}

		nouveau_bo_wr32(nvbo, r->reloc_bo_offset >> 2, data);
	}

	return ret;
}

#ifdef NVIF_CHAN_DEBUG_DUMP
static struct nouveau_bo *
nouveau_gem_pushbuf_bo(struct validate_op *op, u32 pbbo_index)
{
	struct nouveau_bo *nvbo;

	list_for_each_entry(nvbo, &op->list, entry)
		if (nvbo->pbbo_index == pbbo_index)
			return nvbo;
	return NULL;
}

/*
 * nv50cal E4: record whether a userspace pushbuffer contains a semaphore
 * acquire.  E2b cannot read userspace GPU VAs at timeout, so the scan is
 * done here, where the validated BO and its kmap are available.  Only a
 * prefix is scanned; the acquire is normally at the start of the buffer.
 */
static void
nouveau_gem_pushbuf_user_diag(struct nouveau_channel *chan,
			      struct nouveau_bo *nvbo, u64 offset, u32 length)
{
	const u32 max_dw = 256;
	u32 dwords = min_t(u32, length >> 2, max_dw);
	u8 kind = NVIF_CHAN_USER_NONE;
	u32 payload = 0, i;

	if (!nvbo || !dwords)
		return;

	if (!nvbo->kmap.virtual) {
		if (ttm_bo_kmap(&nvbo->bo, 0, PFN_UP(nvbo->bo.base.size),
				&nvbo->kmap))
			return;
	}

	for (i = 0; i < dwords; ) {
		u32 h = nouveau_bo_rd32(nvbo, (offset >> 2) + i);
		u32 op = (h >> 29) & 7, sub = (h >> 13) & 7;
		u32 mthd = (h & 0xfff) << 2, cnt = (h >> 16) & 0x1fff, n;

		if (op == 7 || op == 4) {
			i++;
			continue;
		}
		if (op != 1 && op != 3 && op != 5)
			break;
		n = (op == 5) ? 1 : cnt;
		if (i + 1 + n > dwords)
			break;
		if (sub == 0 && mthd == 0x0010 && n >= 4) {
			u32 d = nouveau_bo_rd32(nvbo, (offset >> 2) + i + 4);
			u32 opc = d & 0xf;

			payload = nouveau_bo_rd32(nvbo, (offset >> 2) + i + 3);
			if (opc == 1 || opc == 4 || opc == 8)
				kind = NVIF_CHAN_USER_ACQUIRE;
			else if (opc == 2 && kind != NVIF_CHAN_USER_ACQUIRE)
				kind = NVIF_CHAN_USER_RELEASE;
			else if (kind == NVIF_CHAN_USER_NONE)
				kind = NVIF_CHAN_USER_OTHER;
		}
		i += 1 + n;
	}

	nvif_chan_gpfifo_user_diag(&chan->chan, kind, payload);
}
#endif

int
nouveau_gem_ioctl_pushbuf(struct drm_device *dev, void *data,
			  struct drm_file *file_priv)
{
	struct nouveau_abi16 *abi16 = nouveau_abi16_get(file_priv);
	struct nouveau_cli *cli = nouveau_cli(file_priv);
	struct nouveau_abi16_chan *temp;
	struct nouveau_drm *drm = nouveau_drm(dev);
	struct drm_nouveau_gem_pushbuf *req = data;
	struct drm_nouveau_gem_pushbuf_push *push;
	struct drm_nouveau_gem_pushbuf_reloc *reloc = NULL;
	struct drm_nouveau_gem_pushbuf_bo *bo;
	struct nouveau_channel *chan = NULL;
	struct validate_op op;
	struct nouveau_fence *fence = NULL;
	int i, j, ret = 0;
	bool do_reloc = false, sync = false;

	if (unlikely(!abi16))
		return -ENOMEM;

	if (unlikely(nouveau_cli_uvmm(cli)))
		return nouveau_abi16_put(abi16, -ENOSYS);

	list_for_each_entry(temp, &abi16->channels, head) {
		if (temp->chan->chid == req->channel) {
			chan = temp->chan;
			break;
		}
	}

	if (!chan)
		return nouveau_abi16_put(abi16, -ENOENT);
	if (unlikely(atomic_read(&chan->killed)))
		return nouveau_abi16_put(abi16, -ENODEV);

	sync = req->vram_available & NOUVEAU_GEM_PUSHBUF_SYNC;

	req->vram_available = drm->gem.vram_available;
	req->gart_available = drm->gem.gart_available;
	if (unlikely(req->nr_push == 0))
		goto out_next;

	if (unlikely(req->nr_push > NOUVEAU_GEM_MAX_PUSH)) {
		NV_PRINTK(err, cli, "pushbuf push count exceeds limit: %d max %d\n",
			 req->nr_push, NOUVEAU_GEM_MAX_PUSH);
		return nouveau_abi16_put(abi16, -EINVAL);
	}

	if (unlikely(req->nr_buffers > NOUVEAU_GEM_MAX_BUFFERS)) {
		NV_PRINTK(err, cli, "pushbuf bo count exceeds limit: %d max %d\n",
			 req->nr_buffers, NOUVEAU_GEM_MAX_BUFFERS);
		return nouveau_abi16_put(abi16, -EINVAL);
	}

	if (unlikely(req->nr_relocs > NOUVEAU_GEM_MAX_RELOCS)) {
		NV_PRINTK(err, cli, "pushbuf reloc count exceeds limit: %d max %d\n",
			 req->nr_relocs, NOUVEAU_GEM_MAX_RELOCS);
		return nouveau_abi16_put(abi16, -EINVAL);
	}

	push = u_memcpya(req->push, req->nr_push, sizeof(*push));
	if (IS_ERR(push))
		return nouveau_abi16_put(abi16, PTR_ERR(push));

	bo = u_memcpya(req->buffers, req->nr_buffers, sizeof(*bo));
	if (IS_ERR(bo)) {
		u_free(push);
		return nouveau_abi16_put(abi16, PTR_ERR(bo));
	}

	/* Ensure all push buffers are on validate list */
	for (i = 0; i < req->nr_push; i++) {
		if (push[i].bo_index >= req->nr_buffers) {
			NV_PRINTK(err, cli, "push %d buffer not in list\n", i);
			ret = -EINVAL;
			goto out_prevalid;
		}
	}

	/* Validate buffer list */
revalidate:
	ret = nouveau_gem_pushbuf_validate(chan, file_priv, bo,
					   req->nr_buffers, &op, &do_reloc);
	if (ret) {
		if (ret != -ERESTARTSYS)
			NV_PRINTK(err, cli, "validate: %d\n", ret);
		goto out_prevalid;
	}

	/* Apply any relocations that are required */
	if (do_reloc) {
		if (!reloc) {
			validate_fini(&op, chan, NULL, bo);
			reloc = u_memcpya(req->relocs, req->nr_relocs, sizeof(*reloc));
			if (IS_ERR(reloc)) {
				ret = PTR_ERR(reloc);
				goto out_prevalid;
			}

			goto revalidate;
		}

		ret = nouveau_gem_pushbuf_reloc_apply(cli, req, reloc, bo);
		if (ret) {
			NV_PRINTK(err, cli, "reloc apply: %d\n", ret);
			goto out;
		}
	}

	if (chan->user.oclass >= NV50_CHANNEL_GPFIFO) {
		ret = nvif_chan_gpfifo_wait(&chan->chan, req->nr_push + 1, 16);
		if (ret) {
			NV_PRINTK(err, cli, "nv50cal_space: %d\n", ret);
			goto out;
		}

		for (i = 0; i < req->nr_push; i++) {
			struct nouveau_vma *vma = (void *)(unsigned long)
				bo[push[i].bo_index].user_priv;
			u64 addr = vma->addr + push[i].offset;
			u32 length = push[i].length & ~NOUVEAU_GEM_PUSHBUF_NO_PREFETCH;
			bool no_prefetch = push[i].length & NOUVEAU_GEM_PUSHBUF_NO_PREFETCH;

			nvif_chan_gpfifo_push(&chan->chan, addr, length, no_prefetch);
#ifdef NVIF_CHAN_DEBUG_DUMP
			nouveau_gem_pushbuf_user_diag(chan,
				nouveau_gem_pushbuf_bo(&op, push[i].bo_index),
				push[i].offset, length);
#endif
		}

		nvif_chan_gpfifo_post(&chan->chan);
	} else
	if (drm->client.device.info.chipset >= 0x25) {
		ret = PUSH_WAIT(&chan->chan.push, req->nr_push * 2);
		if (ret) {
			NV_PRINTK(err, cli, "cal_space: %d\n", ret);
			goto out;
		}

		for (i = 0; i < req->nr_push; i++) {
			struct nouveau_bo *nvbo = (void *)(unsigned long)
				bo[push[i].bo_index].user_priv;

			PUSH_CALL(&chan->chan.push, nvbo->offset + push[i].offset);
			PUSH_DATA(&chan->chan.push, 0);
		}
	} else {
		ret = PUSH_WAIT(&chan->chan.push, req->nr_push * (2 + NOUVEAU_DMA_SKIPS));
		if (ret) {
			NV_PRINTK(err, cli, "jmp_space: %d\n", ret);
			goto out;
		}

		for (i = 0; i < req->nr_push; i++) {
			struct nouveau_bo *nvbo = (void *)(unsigned long)
				bo[push[i].bo_index].user_priv;
			uint32_t cmd;

			cmd = chan->push.addr + ((chan->dma.cur + 2) << 2);
			cmd |= 0x20000000;
			if (unlikely(cmd != req->suffix0)) {
				if (!nvbo->kmap.virtual) {
					ret = ttm_bo_kmap(&nvbo->bo, 0,
							  PFN_UP(nvbo->bo.base.size),
							  &nvbo->kmap);
					if (ret) {
						WIND_RING(chan);
						goto out;
					}
					nvbo->validate_mapped = true;
					nvbo->cpu_kmapped = true;
				}

				nouveau_bo_wr32(nvbo, (push[i].offset +
						push[i].length - 8) / 4, cmd);
			}

			PUSH_JUMP(&chan->chan.push, nvbo->offset + push[i].offset);
			PUSH_DATA(&chan->chan.push, 0);
			for (j = 0; j < NOUVEAU_DMA_SKIPS; j++)
				PUSH_DATA(&chan->chan.push, 0);
		}
	}

	ret = nouveau_fence_new(&fence, chan);
	if (ret) {
		NV_PRINTK(err, cli, "error fencing pushbuf: %d\n", ret);
		WIND_RING(chan);
		goto out;
	}

	if (sync) {
		if (!(ret = nouveau_fence_wait(fence, false, false))) {
			if ((ret = dma_fence_get_status(&fence->base)) == 1)
				ret = 0;
		}
	}

out:
	validate_fini(&op, chan, fence, bo);
	nouveau_fence_unref(&fence);

	if (do_reloc) {
		struct drm_nouveau_gem_pushbuf_bo __user *upbbo =
			u64_to_user_ptr(req->buffers);

		for (i = 0; i < req->nr_buffers; i++) {
			if (bo[i].presumed.valid)
				continue;

			if (copy_to_user(&upbbo[i].presumed, &bo[i].presumed,
					 sizeof(bo[i].presumed))) {
				ret = -EFAULT;
				break;
			}
		}
	}
out_prevalid:
	if (!IS_ERR(reloc))
		u_free(reloc);
	u_free(bo);
	u_free(push);

out_next:
	if (chan->user.oclass >= NV50_CHANNEL_GPFIFO) {
		req->suffix0 = 0x00000000;
		req->suffix1 = 0x00000000;
	} else
	if (drm->client.device.info.chipset >= 0x25) {
		req->suffix0 = 0x00020000;
		req->suffix1 = 0x00000000;
	} else {
		req->suffix0 = 0x20000000 |
			      (chan->push.addr + ((chan->dma.cur + 2) << 2));
		req->suffix1 = 0x00000000;
	}

	return nouveau_abi16_put(abi16, ret);
}

int
nouveau_gem_ioctl_cpu_prep(struct drm_device *dev, void *data,
			   struct drm_file *file_priv)
{
	struct drm_nouveau_gem_cpu_prep *req = data;
	struct drm_gem_object *gem;
	struct nouveau_bo *nvbo;
	bool no_wait = !!(req->flags & NOUVEAU_GEM_CPU_PREP_NOWAIT);
	bool write = !!(req->flags & NOUVEAU_GEM_CPU_PREP_WRITE);
	enum dma_resv_usage usage = dma_resv_usage_rw(write);
	unsigned long timeout = no_wait ? 0 : 30 * HZ;
	long lret;
	int ret;

	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;
	nvbo = nouveau_gem_object(gem);

	/*
	 * Wait without the reservation: VM_BIND BOs share theirs with the whole
	 * address space, and holding it would stall every other submission, or
	 * the job being waited for. Then recheck with it held, so that no new
	 * GPU write can be added before the cache invalidate, and the backing
	 * pages can't move during it.
	 */
	for (;;) {
		bool idle;

		lret = dma_resv_wait_timeout(nvbo->bo.base.resv, usage, true,
					     timeout);
		if (lret <= 0) {
			ret = lret ? lret : -EBUSY;
			break;
		}

		ret = ttm_bo_reserve(&nvbo->bo, true, no_wait, NULL);
		if (ret)
			break;

		idle = dma_resv_test_signaled(nvbo->bo.base.resv, usage);
		if (idle)
			nouveau_bo_sync_for_cpu(nvbo);
		ttm_bo_unreserve(&nvbo->bo);
		if (idle)
			break;

		if (no_wait) {
			ret = -EBUSY;
			break;
		}
		timeout = lret;
	}

	drm_gem_object_put(gem);

	return ret;
}

int
nouveau_gem_ioctl_cpu_fini(struct drm_device *dev, void *data,
			   struct drm_file *file_priv)
{
	struct drm_nouveau_gem_cpu_fini *req = data;
	struct drm_gem_object *gem;
	struct nouveau_bo *nvbo;
	int ret;

	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;
	nvbo = nouveau_gem_object(gem);

	/* The sync uses fields the reservation protects */
	ret = ttm_bo_reserve(&nvbo->bo, true, false, NULL);
	if (!ret) {
		nouveau_bo_sync_dirty(nvbo);
		ttm_bo_unreserve(&nvbo->bo);
	}
	drm_gem_object_put(gem);
	return ret;
}

/* Convert UAPI range direction to Linux dma_data_direction.
 *
 * UAPI values: DMA_TO_DEVICE_RANGE=0, DMA_FROM_DEVICE_RANGE=1,
 *              DMA_BIDIRECTIONAL_RANGE=2
 * Linux enum : DMA_TO_DEVICE=1, DMA_FROM_DEVICE=2, DMA_BIDIRECTIONAL=0
 *
 * Returns the converted direction, or -EINVAL for unknown values.
 */
int
nouveau_gem_range_direction_from_uapi(u32 uapi_direction)
{
	switch (uapi_direction) {
	case DMA_TO_DEVICE_RANGE:
		return DMA_TO_DEVICE;
	case DMA_FROM_DEVICE_RANGE:
		return DMA_FROM_DEVICE;
	case DMA_BIDIRECTIONAL_RANGE:
		return DMA_BIDIRECTIONAL;
	default:
		return -EINVAL;
	}
}

int
nouveau_gem_ioctl_pin(struct drm_device *dev, void *data,
		      struct drm_file *file_priv)
{
	struct drm_nouveau_gem_pin *req = data;
	struct nouveau_uvmm *uvmm = nouveau_cli_uvmm(nouveau_cli(file_priv));
	struct drm_gem_object *gem;
	struct nouveau_bo *nvbo;
	int ret;

	if (req->flags || req->atom_size || req->budget)
		return -EINVAL;
	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;
	nvbo = nouveau_gem_object(gem);
	if (!uvmm || !nvbo->no_share ||
	    drm_gpuvm_resv(&uvmm->base) != gem->resv) {
		ret = -EOPNOTSUPP;
		goto out_put;
	}
	ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
	if (ret)
		goto out_put;
	ret = nouveau_bo_user_pin_locked(nvbo);
	if (!ret) {
		req->atom_size = dma_get_cache_alignment();
		req->budget = NOUVEAU_GEM_PIN_BUDGET;
	}
	ttm_bo_unreserve(&nvbo->bo);
out_put:
	drm_gem_object_put(gem);
	return ret;
}

int
nouveau_gem_ioctl_cpu_prep_range(struct drm_device *dev, void *data,
				 struct drm_file *file_priv)
{
	struct drm_nouveau_gem_cpu_prep_range *req = data;
	struct drm_gem_object *gem;
	struct nouveau_bo *nvbo;
	enum dma_data_direction direction;
	int ret;

	if (req->flags || req->pad)
		return -EINVAL;

	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;
	nvbo = nouveau_gem_object(gem);

	/* Convert and validate direction: CPU_PREP means CPU will read
	 * after GPU wrote, i.e. DMA_FROM_DEVICE (GPU→CPU).
	 */
	direction = nouveau_gem_range_direction_from_uapi(req->direction);
	if (direction < 0 || direction != DMA_FROM_DEVICE) {
		ret = -EINVAL;
		goto out_put;
	}

	/* Range validation is also done inside nouveau_bo_sync_range_for_cpu,
	 * but reject obviously invalid ranges early.
	 */
	if (req->size == 0 || req->offset >= nvbo->bo.base.size ||
	    req->size > nvbo->bo.base.size - req->offset) {
		ret = -EINVAL;
		goto out_put;
	}

	/* Reserve the BO to protect against move/evict changing
	 * dma_address/pages during the sync operation.
	 */
	ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
	if (ret != 0)
		goto out_put;

	ret = nouveau_bo_sync_range_for_cpu(nvbo, req->offset, req->size,
					    direction);

	ttm_bo_unreserve(&nvbo->bo);
out_put:
	drm_gem_object_put(gem);
	return ret;
}

int
nouveau_gem_ioctl_cpu_fini_range(struct drm_device *dev, void *data,
				 struct drm_file *file_priv)
{
	struct drm_nouveau_gem_cpu_fini_range *req = data;
	struct drm_gem_object *gem;
	struct nouveau_bo *nvbo;
	enum dma_data_direction direction;
	int ret;

	if (req->flags || req->pad)
		return -EINVAL;

	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;
	nvbo = nouveau_gem_object(gem);

	/* Convert and validate direction: CPU_FINI means CPU wrote and
	 * GPU will read, i.e. DMA_TO_DEVICE (CPU→GPU).
	 */
	direction = nouveau_gem_range_direction_from_uapi(req->direction);
	if (direction < 0 || direction != DMA_TO_DEVICE) {
		ret = -EINVAL;
		goto out_put;
	}

	if (req->size == 0 || req->offset >= nvbo->bo.base.size ||
	    req->size > nvbo->bo.base.size - req->offset) {
		ret = -EINVAL;
		goto out_put;
	}

	ret = ttm_bo_reserve(&nvbo->bo, false, false, NULL);
	if (ret != 0)
		goto out_put;

	ret = nouveau_bo_sync_range_for_device(nvbo, req->offset, req->size,
					       direction);

	ttm_bo_unreserve(&nvbo->bo);
out_put:
	drm_gem_object_put(gem);
	return ret;
}

int
nouveau_gem_ioctl_info(struct drm_device *dev, void *data,
		       struct drm_file *file_priv)
{
	struct drm_nouveau_gem_info *req = data;
	struct drm_gem_object *gem;
	int ret;

	gem = drm_gem_object_lookup(file_priv, req->handle);
	if (!gem)
		return -ENOENT;

	ret = nouveau_gem_info(file_priv, gem, req);
	drm_gem_object_put(gem);
	return ret;
}
