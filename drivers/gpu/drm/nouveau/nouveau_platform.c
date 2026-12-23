/*
 * Copyright (c) 2014, NVIDIA CORPORATION. All rights reserved.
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include <linux/suspend.h>
#include <soc/tegra/pmc.h>

#include "nouveau_platform.h"

#include <nvkm/subdev/clk/gk20a_devfreq.h>

#define NOUVEAU_PLATFORM_START_ATTEMPTS	3

static int nouveau_platform_probe(struct platform_device *pdev)
{
	const struct nvkm_device_tegra_func *func;
	struct nvkm_device *device = NULL;
	struct drm_device *drm;

	func = of_device_get_match_data(&pdev->dev);

	drm = nouveau_platform_device_create(func, pdev, &device);
	return PTR_ERR_OR_ZERO(drm);
}

static void nouveau_platform_remove(struct platform_device *pdev)
{
	struct nouveau_drm *drm = platform_get_drvdata(pdev);

	nouveau_drm_device_remove(drm);
}

#ifdef CONFIG_PM_SLEEP
static bool nouveau_platform_loses_context(struct device *dev)
{
	const struct nvkm_device_tegra_func *func = of_device_get_match_data(dev);

	return func && func->loses_context_in_lp0 && !dev->pm_domain &&
	       pm_suspend_target_state == PM_SUSPEND_MEM &&
	       tegra_pmc_get_suspend_mode() == TEGRA_SUSPEND_LP0;
}

static struct nvkm_device_tegra *nouveau_platform_tegra(struct device *dev)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);

	return drm->nvkm->func->tegra(drm->nvkm);
}

/*
 * Start the GPU after its state was suspended. A failed start stops every
 * unit again and keeps the saved state, so repeat it after a power cycle.
 * After the last attempt, leave the supply as it is.
 */
static int nouveau_platform_start(struct device *dev, bool runtime)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	int ret, attempt = 1;

	for (;;) {
		ret = tdev->off ? nvkm_device_tegra_power_up(tdev) : 0;
		if (!ret)
			ret = nouveau_do_resume(dev_get_drvdata(dev), runtime);
		if (!ret)
			return 0;
		if (!tdev->can_power_off || attempt++ == NOUVEAU_PLATFORM_START_ATTEMPTS)
			return ret;

		dev_warn(dev, "failed to start the GPU, trying again: %d\n", ret);
		nvkm_device_tegra_power_down(tdev);
	}
}

static int nouveau_platform_suspend(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	bool off = nouveau_platform_loses_context(dev);
	int ret;

	/* An earlier resume could not restore the GPU. */
	if (drm_dev_is_unplugged(drm->dev))
		return 0;

	/*
	 * A running job cannot be stopped and continued, and the display may
	 * wait for it without a time limit. So cancel sleep if it does not end.
	 */
	if (off) {
		ret = nouveau_drm_wait_idle(drm, 3 * HZ);
		if (ret)
			return ret;
	}

	ret = gk20a_devfreq_suspend(dev);
	if (ret || !off)
		return ret;

	ret = nouveau_do_suspend(drm, false);
	if (ret) {
		gk20a_devfreq_resume(dev);
		return ret;
	}

	/* The memory controller must stop GPU requests before power goes. */
	tdev->idle = tdev->rst_mc && tdev->vdd;
	tdev->suspended = true;

	return 0;
}

static int nouveau_platform_suspend_noirq(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	int ret;

	if (!tdev->idle)
		return 0;

	ret = nvkm_device_tegra_power_down(tdev);
	if (ret)
		dev_warn(dev, "GPU stays powered during sleep: %d\n", ret);

	return 0;
}

static int nouveau_platform_resume_noirq(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	int ret;

	if (!tdev->idle || !tdev->off)
		return 0;

	ret = nvkm_device_tegra_power_up(tdev);
	if (ret)
		dev_err(dev, "failed to power up the GPU: %d\n", ret);

	return 0;
}

static int nouveau_platform_resume(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	int ret;

	if (tdev->suspended) {
		tdev->suspended = false;
		tdev->idle = false;

		/* WB0 leaves GK20A in reset. No GPU MMIO is safe until release. */
		ret = tdev->off ? 0 : nvkm_device_tegra_reset(tdev);
		if (!ret)
			ret = nouveau_platform_start(dev, false);

		/* The system can run without the GPU, so only drop the device. */
		if (ret) {
			dev_err(dev, "GPU is not available until reboot: %d\n", ret);
			drm_dev_unplug(drm->dev);
			return 0;
		}
	} else if (drm_dev_is_unplugged(drm->dev)) {
		return 0;
	}

	return gk20a_devfreq_resume(dev);
}

static const struct dev_pm_ops nouveau_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(nouveau_platform_suspend, nouveau_platform_resume)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(nouveau_platform_suspend_noirq,
				  nouveau_platform_resume_noirq)
};
#endif

#if IS_ENABLED(CONFIG_OF)
static const struct nvkm_device_tegra_func gk20a_platform_data = {
	.iommu_bit = 34,
	.loses_context_in_lp0 = true,
	.require_vdd = true,
};

static const struct nvkm_device_tegra_func gm20b_platform_data = {
	.iommu_bit = 34,
	.require_vdd = true,
	.require_ref_clk = true,
};

static const struct nvkm_device_tegra_func gp10b_platform_data = {
	.iommu_bit = 36,
	/* power provided by generic PM domains */
	.require_vdd = false,
};

static const struct of_device_id nouveau_platform_match[] = {
	{
		.compatible = "nvidia,gk20a",
		.data = &gk20a_platform_data,
	},
	{
		.compatible = "nvidia,gm20b",
		.data = &gm20b_platform_data,
	},
	{
		.compatible = "nvidia,gp10b",
		.data = &gp10b_platform_data,
	},
	{ }
};

MODULE_DEVICE_TABLE(of, nouveau_platform_match);
#endif

/* The GPU supply must not change any more when the PMIC turns the system off. */
static void nouveau_platform_shutdown(struct platform_device *pdev)
{
	gk20a_devfreq_suspend(&pdev->dev);
}

struct platform_driver nouveau_platform_driver = {
	.driver = {
		.name = "nouveau",
		.of_match_table = of_match_ptr(nouveau_platform_match),
#ifdef CONFIG_PM_SLEEP
		.pm = &nouveau_pm_ops,
#endif
	},
	.probe = nouveau_platform_probe,
	.remove = nouveau_platform_remove,
	.shutdown = nouveau_platform_shutdown,
};
