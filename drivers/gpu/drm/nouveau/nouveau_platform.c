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
#include <linux/pm_runtime.h>
#include <linux/suspend.h>
#include <soc/tegra/pmc.h>

#include "nouveau_platform.h"
#include "nouveau_hwmon.h"

#include <nvkm/subdev/clk/gk20a_devfreq.h>

#define NOUVEAU_PLATFORM_AUTOSUSPEND_MS	1000
#define NOUVEAU_PLATFORM_START_ATTEMPTS	3

static void nouveau_platform_unplug_lost(struct nouveau_drm *drm)
{
	if (!drm_dev_is_unplugged(drm->dev))
		drm_dev_unplug(drm->dev);
}

/* A caller of the failed resume can be inside drm_dev_enter(). */
static void nouveau_platform_lost_work(struct work_struct *work)
{
	nouveau_platform_unplug_lost(container_of(work, struct nouveau_drm, lost_work));
}

static void nouveau_platform_rpm_init(struct nouveau_drm *drm)
{
	struct device *dev = drm->rpm_dev;

	if (!dev)
		return;

	INIT_WORK(&drm->lost_work, nouveau_platform_lost_work);
	pm_runtime_set_active(dev);
	pm_runtime_set_autosuspend_delay(dev, NOUVEAU_PLATFORM_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	if (!nouveau_runtime_pm)
		pm_runtime_forbid(dev);
	pm_runtime_mark_last_busy(dev);
	pm_runtime_enable(dev);
	pm_request_autosuspend(dev);
}

static int nouveau_platform_probe(struct platform_device *pdev)
{
	const struct nvkm_device_tegra_func *func;
	struct nvkm_device *device = NULL;
	struct drm_device *drm;

	func = of_device_get_match_data(&pdev->dev);

	drm = nouveau_platform_device_create(func, pdev, &device);
	if (IS_ERR(drm))
		return PTR_ERR(drm);

	nouveau_platform_rpm_init(nouveau_drm(drm));
	return 0;
}

static void nouveau_platform_remove(struct platform_device *pdev)
{
	struct nouveau_drm *drm = platform_get_drvdata(pdev);
	struct device *dev = drm->rpm_dev;

	if (dev) {
		/* The teardown needs the GPU. */
		pm_runtime_get_sync(dev);
		cancel_work_sync(&drm->lost_work);
	}

	/* Without runtime PM, only this keeps the clients off the GPU. */
	if (drm->lost)
		nouveau_platform_unplug_lost(drm);
	if (dev)
		pm_runtime_disable(dev);

	/* The registers of a lost GPU can hang the CPU, so only turn it off. */
	if (drm->lost) {
		nouveau_hwmon_fini(drm->dev);
		nvkm_device_tegra_power_down(drm->nvkm->func->tegra(drm->nvkm));
		gk20a_devfreq_fini(drm->nvkm);
	} else {
		nouveau_drm_device_remove(drm);
	}

	if (dev) {
		pm_runtime_dont_use_autosuspend(dev);
		pm_runtime_set_suspended(dev);
		pm_runtime_put_noidle(dev);
	}
}

static __maybe_unused struct nvkm_device_tegra *
nouveau_platform_tegra(struct device *dev)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);

	return drm->nvkm->func->tegra(drm->nvkm);
}

#ifdef CONFIG_PM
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

/* A lost GPU cannot be torn down, so its data and the driver stay in memory. */
static void nouveau_platform_set_lost(struct nouveau_drm *drm)
{
	drm->lost = true;
	__module_get(THIS_MODULE);
}

static int nouveau_platform_restore(struct device *dev)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	int ret;

	ret = nouveau_platform_start(dev, true);
	if (ret) {
		dev_err(dev, "GPU is not available until reboot: %d\n", ret);
		nouveau_platform_set_lost(drm);
		schedule_work(&drm->lost_work);
		return -ENODEV;
	}

	ret = gk20a_devfreq_resume(dev);
	if (ret)
		dev_warn(dev, "failed to resume devfreq: %d\n", ret);
	return 0;
}

/* The PM core keeps any error other than -EBUSY and -EAGAIN for good. */
static int nouveau_platform_runtime_suspend(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	int ret;

	/* The user may have disabled it, or the GPU did not come back. */
	if (!drm->rpm_dev || !nouveau_runtime_pm || drm->lost || drm_dev_is_unplugged(drm->dev))
		return -EBUSY;

	ret = gk20a_devfreq_suspend(dev);
	if (ret)
		goto busy;

	ret = nouveau_do_suspend(drm, true);
	if (ret) {
		gk20a_devfreq_resume(dev);
		goto busy;
	}

	ret = nvkm_device_tegra_power_down(tdev);
	if (ret)
		dev_warn(dev, "GPU supply stays on: %d\n", ret);
	/* A lost GPU must not stay active, or its next user would access it. */
	if (!tdev->off && !nouveau_platform_restore(dev))
		goto busy;

	return 0;

busy:
	pm_runtime_mark_last_busy(dev);
	return -EBUSY;
}

static int nouveau_platform_runtime_resume(struct device *dev)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);

	if (drm->lost)
		return -ENODEV;

	return nouveau_platform_restore(dev);
}

static bool nouveau_platform_loses_context(struct device *dev)
{
	const struct nvkm_device_tegra_func *func = of_device_get_match_data(dev);

	return func && func->loses_context_in_lp0 && !dev->pm_domain &&
	       pm_suspend_target_state == PM_SUSPEND_MEM &&
	       tegra_pmc_get_suspend_mode() == TEGRA_SUSPEND_LP0;
}

static int nouveau_platform_suspend(struct device *dev)
{
	struct nvkm_device_tegra *tdev = nouveau_platform_tegra(dev);
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	bool off = tdev->can_power_off || nouveau_platform_loses_context(dev);
	int ret;

	/* Nothing uses an idle GPU until user space runs again. */
	if (drm->rpm_dev) {
		drm->sleeps_off = true;
		pm_runtime_disable(dev);
		if (tdev->off && pm_runtime_status_suspended(dev))
			return 0;
		pm_runtime_enable(dev);
		drm->sleeps_off = false;
	}

	/* Keep the GPU active until the end of resume. */
	ret = pm_runtime_get_sync(dev);

	/* An earlier resume could not restore the GPU. */
	if ((ret < 0 && ret != -EACCES) || drm_dev_is_unplugged(drm->dev))
		return 0;

	/*
	 * A running job cannot be stopped and continued, and the display may
	 * wait for it without a time limit. So cancel sleep if it does not end.
	 */
	if (off) {
		ret = nouveau_drm_wait_idle(drm, 3 * HZ);
		if (ret)
			goto put;
	}

	ret = gk20a_devfreq_suspend(dev);
	if (ret)
		goto put;
	if (!off)
		return 0;

	ret = nouveau_do_suspend(drm, false);
	if (ret) {
		gk20a_devfreq_resume(dev);
		goto put;
	}

	tdev->idle = tdev->can_power_off;
	tdev->suspended = true;

	return 0;

put:
	pm_runtime_put_autosuspend(dev);
	return ret;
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
	int ret = 0;

	if (drm->sleeps_off) {
		pm_runtime_enable(dev);
		drm->sleeps_off = false;
		return 0;
	}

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
			nouveau_platform_set_lost(drm);
			nouveau_platform_unplug_lost(drm);
			ret = 0;
			goto put;
		}
	} else if (tdev->off || drm->lost || drm_dev_is_unplugged(drm->dev)) {
		goto put;
	}

	ret = gk20a_devfreq_resume(dev);
put:
	pm_runtime_put_autosuspend(dev);
	return ret;
}

static const struct dev_pm_ops nouveau_pm_ops = {
	RUNTIME_PM_OPS(nouveau_platform_runtime_suspend,
		       nouveau_platform_runtime_resume, NULL)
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
	/* A later resume would turn the supply on and change the clock. */
	pm_runtime_get_sync(&pdev->dev);
	gk20a_devfreq_suspend(&pdev->dev);
}

struct platform_driver nouveau_platform_driver = {
	.driver = {
		.name = "nouveau",
		.of_match_table = of_match_ptr(nouveau_platform_match),
#ifdef CONFIG_PM
		.pm = &nouveau_pm_ops,
#endif
	},
	.probe = nouveau_platform_probe,
	.remove = nouveau_platform_remove,
	.shutdown = nouveau_platform_shutdown,
};
