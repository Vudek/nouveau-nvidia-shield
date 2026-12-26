// SPDX-License-Identifier: MIT
#include <linux/clk.h>
#include <linux/interconnect.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/devfreq_cooling.h>

#include <drm/drm_managed.h>

#include <subdev/clk.h>

#include "nouveau_drv.h"
#include "nouveau_chan.h"
#include "priv.h"
#include "gk20a_devfreq.h"
#include "gk20a.h"
#include "gp10b.h"

#define PMU_BUSY_CYCLES_NORM_MAX		1000U

#define PWR_PMU_IDLE_COUNTER_TOTAL		0U
#define PWR_PMU_IDLE_COUNTER_BUSY		4U

#define PWR_PMU_IDLE_COUNT_REG_OFFSET		0x0010A508U
#define PWR_PMU_IDLE_COUNT_REG_SIZE		16U
#define PWR_PMU_IDLE_COUNT_MASK			0x7FFFFFFFU
#define PWR_PMU_IDLE_COUNT_RESET_VALUE		(0x1U << 31U)

#define PWR_PMU_IDLE_INTR_REG_OFFSET		0x0010A9E8U
#define PWR_PMU_IDLE_INTR_ENABLE_VALUE		0U

#define PWR_PMU_IDLE_INTR_STATUS_REG_OFFSET	0x0010A9ECU
#define PWR_PMU_IDLE_INTR_STATUS_MASK		0x00000001U
#define PWR_PMU_IDLE_INTR_STATUS_RESET_VALUE	0x1U

#define PWR_PMU_IDLE_THRESHOLD_REG_OFFSET	0x0010A8A0U
#define PWR_PMU_IDLE_THRESHOLD_REG_SIZE		4U
#define PWR_PMU_IDLE_THRESHOLD_MAX_VALUE	0x7FFFFFFFU

#define PWR_PMU_IDLE_CTRL_REG_OFFSET		0x0010A50CU
#define PWR_PMU_IDLE_CTRL_REG_SIZE		16U
#define PWR_PMU_IDLE_CTRL_VALUE_MASK		0x3U
#define PWR_PMU_IDLE_CTRL_VALUE_BUSY		0x2U
#define PWR_PMU_IDLE_CTRL_VALUE_ALWAYS		0x3U
#define PWR_PMU_IDLE_CTRL_FILTER_MASK		(0x1U << 2)
#define PWR_PMU_IDLE_CTRL_FILTER_DISABLED	0x0U

#define PWR_PMU_IDLE_MASK_REG_OFFSET		0x0010A504U
#define PWR_PMU_IDLE_MASK_REG_SIZE		16U
#define PWM_PMU_IDLE_MASK_GR_ENABLED		0x1U
#define PWM_PMU_IDLE_MASK_CE_2_ENABLED		0x200000U

/*
 * Memory bandwidth to request, as NVIDIA's driver does: GK20A moves up to 32
 * bytes per GPU clock and its emc3d ratio asks for 75 % of that. It is scaled
 * by the load of the last poll, so that an idle GPU at a high clock does not
 * hold the memory clock up.
 */
#define GK20A_EMC_BYTES_PER_CLK			32U
#define GK20A_EMC_RATIO_MAX			750U	/* per mille */

/**
 * struct gk20a_devfreq - Device frequency management
 */
struct gk20a_devfreq {
	/** @devfreq: devfreq device. */
	struct devfreq *devfreq;
	/** @profile: Per-instance callback profile and initial frequency. */
	struct devfreq_dev_profile profile;
	/** @opps: Private registration tokens, never lookup references. */
	struct dev_pm_opp **opps;
	int nr_opps;

	/** @lock: Serializes GPU access of the callbacks with suspend. */
	struct mutex lock;

	/** @off: Do not access the GPU, protected by @lock. */
	bool off;

	/** @resuming: There is no load to report yet, protected by @lock. */
	bool resuming;

	/** @cur_freq: The last requested frequency in Hz. */
	unsigned long cur_freq;

	/** @regs: Device registers. */
	void __iomem *regs;

	/** @gov_data: Governor data. */
	struct devfreq_simple_ondemand_data gov_data;

	/** @busy_time: Busy time. */
	ktime_t busy_time;

	/** @total_time: Total time. */
	ktime_t total_time;

	/** @time_last_update: Last update time. */
	ktime_t time_last_update;

	/** @cooling: devfreq thermal cooling device. */
	struct thermal_cooling_device *cooling;

	/** @icc_read: Memory path of the GPU's reads, NULL if the DT has none. */
	struct icc_path *icc_read;

	/** @icc_write: Memory path of the GPU's writes, NULL if the DT has none. */
	struct icc_path *icc_write;

	/** @load: Busy share of the last polling period, in per mille. */
	u32 load;

	/** @kbps: Memory bandwidth last requested, in kB/s. */
	u32 kbps;
};

/*
 * Runtime-tunable GPU devfreq parameters. The defaults match the values that
 * were hardcoded before; they can be overridden at module load, e.g.
 *
 *   options nouveau gpu_upthreshold=20 gpu_polling_ms=20
 *
 * A lower upthreshold makes the GPU ramp up for shorter/burstier work (video
 * composition, WebRender), at some power/thermal cost.
 */
static unsigned int gpu_polling_ms = 50;
module_param_named(gpu_polling_ms, gpu_polling_ms, uint, 0644);
MODULE_PARM_DESC(gpu_polling_ms, "GPU devfreq polling interval in ms (default 50)");

static unsigned int gpu_upthreshold = 45;
module_param_named(gpu_upthreshold, gpu_upthreshold, uint, 0644);
MODULE_PARM_DESC(gpu_upthreshold, "GPU simple_ondemand upthreshold in percent (default 45)");

static unsigned int gpu_downdifferential = 5;
module_param_named(gpu_downdifferential, gpu_downdifferential, uint, 0644);
MODULE_PARM_DESC(gpu_downdifferential, "GPU simple_ondemand down differential in percent (default 5)");

static struct gk20a_devfreq *dev_to_gk20a_devfreq(struct device *dev)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct nvkm_subdev *subdev = nvkm_device_subdev(drm->nvkm, NVKM_SUBDEV_CLK, 0);
	struct nvkm_clk *base = nvkm_clk(subdev);

	switch (drm->nvkm->chipset) {
	case 0x13b: return gp10b_clk(base)->devfreq; break;
	default: return gk20a_clk(base)->devfreq; break;
	}
}

static void gk20a_pmu_init_perfmon_counter(struct gk20a_devfreq *gdevfreq)
{
	u32 data;

	// Set pmu idle intr status bit on total counter overflow
	writel(PWR_PMU_IDLE_INTR_ENABLE_VALUE,
	       gdevfreq->regs + PWR_PMU_IDLE_INTR_REG_OFFSET);

	writel(PWR_PMU_IDLE_THRESHOLD_MAX_VALUE,
	       gdevfreq->regs + PWR_PMU_IDLE_THRESHOLD_REG_OFFSET +
	       (PWR_PMU_IDLE_COUNTER_TOTAL * PWR_PMU_IDLE_THRESHOLD_REG_SIZE));

	// Setup counter for total cycles
	data = readl(gdevfreq->regs + PWR_PMU_IDLE_CTRL_REG_OFFSET +
		     (PWR_PMU_IDLE_COUNTER_TOTAL * PWR_PMU_IDLE_CTRL_REG_SIZE));
	data &= ~(PWR_PMU_IDLE_CTRL_VALUE_MASK | PWR_PMU_IDLE_CTRL_FILTER_MASK);
	data |= PWR_PMU_IDLE_CTRL_VALUE_ALWAYS | PWR_PMU_IDLE_CTRL_FILTER_DISABLED;
	writel(data, gdevfreq->regs + PWR_PMU_IDLE_CTRL_REG_OFFSET +
		     (PWR_PMU_IDLE_COUNTER_TOTAL * PWR_PMU_IDLE_CTRL_REG_SIZE));

	// Setup counter for busy cycles
	writel(PWM_PMU_IDLE_MASK_GR_ENABLED | PWM_PMU_IDLE_MASK_CE_2_ENABLED,
	       gdevfreq->regs + PWR_PMU_IDLE_MASK_REG_OFFSET +
	       (PWR_PMU_IDLE_COUNTER_BUSY * PWR_PMU_IDLE_MASK_REG_SIZE));

	data = readl(gdevfreq->regs + PWR_PMU_IDLE_CTRL_REG_OFFSET +
		     (PWR_PMU_IDLE_COUNTER_BUSY * PWR_PMU_IDLE_CTRL_REG_SIZE));
	data &= ~(PWR_PMU_IDLE_CTRL_VALUE_MASK | PWR_PMU_IDLE_CTRL_FILTER_MASK);
	data |= PWR_PMU_IDLE_CTRL_VALUE_BUSY | PWR_PMU_IDLE_CTRL_FILTER_DISABLED;
	writel(data, gdevfreq->regs + PWR_PMU_IDLE_CTRL_REG_OFFSET +
		     (PWR_PMU_IDLE_COUNTER_BUSY * PWR_PMU_IDLE_CTRL_REG_SIZE));
}

static u32 gk20a_pmu_read_idle_counter(struct gk20a_devfreq *gdevfreq, u32 counter_id)
{
	u32 ret;

	ret = readl(gdevfreq->regs + PWR_PMU_IDLE_COUNT_REG_OFFSET +
		    (counter_id * PWR_PMU_IDLE_COUNT_REG_SIZE));

	return ret & PWR_PMU_IDLE_COUNT_MASK;
}

static void gk20a_pmu_reset_idle_counter(struct gk20a_devfreq *gdevfreq, u32 counter_id)
{
	writel(PWR_PMU_IDLE_COUNT_RESET_VALUE, gdevfreq->regs + PWR_PMU_IDLE_COUNT_REG_OFFSET +
					       (counter_id * PWR_PMU_IDLE_COUNT_REG_SIZE));
}

static u32 gk20a_pmu_read_idle_intr_status(struct gk20a_devfreq *gdevfreq)
{
	u32 ret;

	ret = readl(gdevfreq->regs + PWR_PMU_IDLE_INTR_STATUS_REG_OFFSET);

	return ret & PWR_PMU_IDLE_INTR_STATUS_MASK;
}

static void gk20a_pmu_clear_idle_intr_status(struct gk20a_devfreq *gdevfreq)
{
	writel(PWR_PMU_IDLE_INTR_STATUS_RESET_VALUE,
	       gdevfreq->regs + PWR_PMU_IDLE_INTR_STATUS_REG_OFFSET);
}

static void gk20a_devfreq_update_utilization(struct gk20a_devfreq *gdevfreq)
{
	ktime_t now, last;
	u64 busy_cycles, total_cycles;
	u32 norm, intr_status;

	now = ktime_get();
	last = gdevfreq->time_last_update;
	gdevfreq->total_time = ktime_us_delta(now, last);

	busy_cycles = gk20a_pmu_read_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_BUSY);
	total_cycles = gk20a_pmu_read_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_TOTAL);
	intr_status = gk20a_pmu_read_idle_intr_status(gdevfreq);

	gk20a_pmu_reset_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_BUSY);
	gk20a_pmu_reset_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_TOTAL);

	if (intr_status != 0UL) {
		norm = PMU_BUSY_CYCLES_NORM_MAX;
		gk20a_pmu_clear_idle_intr_status(gdevfreq);
	} else if (total_cycles == 0ULL || busy_cycles > total_cycles) {
		norm = PMU_BUSY_CYCLES_NORM_MAX;
	} else {
		norm = (u32)div64_u64(busy_cycles * PMU_BUSY_CYCLES_NORM_MAX,
				total_cycles);
	}

	gdevfreq->busy_time = div_u64(gdevfreq->total_time * norm, PMU_BUSY_CYCLES_NORM_MAX);
	gdevfreq->time_last_update = now;
	gdevfreq->load = norm;
}

static void gk20a_devfreq_set_bw(struct gk20a_devfreq *gdevfreq, unsigned long freq)
{
	u32 ratio = min(gdevfreq->load, GK20A_EMC_RATIO_MAX);
	u32 kbps = div_u64((u64)freq * GK20A_EMC_BYTES_PER_CLK * ratio, 1000 * 1000);

	/* Changes below 1/16 are not worth another walk over all requests. */
	if (kbps == gdevfreq->kbps ||
	    (kbps && abs_diff(kbps, gdevfreq->kbps) <= gdevfreq->kbps / 16))
		return;
	gdevfreq->kbps = kbps;

	/* Average bandwidth, because it adds up with the display's. */
	icc_set_bw(gdevfreq->icc_read, kBps_to_icc(kbps / 4 * 3), 0);
	icc_set_bw(gdevfreq->icc_write, kBps_to_icc(kbps / 4), 0);
}

/* Without power or after removal, only report what is known. */
static bool gk20a_devfreq_is_off(struct nouveau_drm *drm, struct gk20a_devfreq *gdevfreq)
{
	return gdevfreq->off || drm_dev_is_unplugged(drm->dev);
}

static int gk20a_devfreq_target(struct device *dev, unsigned long *freq,
				u32 flags)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct nvkm_subdev *subdev = nvkm_device_subdev(drm->nvkm, NVKM_SUBDEV_CLK, 0);
	struct nvkm_clk *base = nvkm_clk(subdev);
	struct nvkm_pstate *pstates = base->func->pstates;
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);
	int nr_pstates = base->func->nr_pstates;
	int i, ret;

	guard(mutex)(&gdevfreq->lock);
	if (gk20a_devfreq_is_off(drm, gdevfreq)) {
		*freq = gdevfreq->cur_freq;
		return 0;
	}

	for (i = 0; i < nr_pstates - 1; i++)
		if (pstates[i].base.domain[nv_clk_src_gpc] * GK20A_CLK_GPC_MDIV >= *freq)
			break;

	/*
	 * devfreq calls this on every poll, also when the frequency stays the
	 * same. Each nvkm_clk_ustate() queues the pstate work, which asks every
	 * power supply whether it is online, so only do it for a new pstate.
	 */
	if (base->pstate != i) {
		ret = nvkm_clk_ustate(base, pstates[i].pstate, 0);
		ret |= nvkm_clk_ustate(base, pstates[i].pstate, 1);
		if (ret) {
			nvkm_error(subdev, "cannot update clock\n");
			return ret;
		}
	}

	*freq = pstates[i].base.domain[nv_clk_src_gpc] * GK20A_CLK_GPC_MDIV;
	gdevfreq->cur_freq = *freq;
	gk20a_devfreq_set_bw(gdevfreq, *freq);

	return 0;
}

static unsigned long gk20a_devfreq_read_freq(struct device *dev,
					     struct gk20a_devfreq *gdevfreq)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct nvkm_subdev *subdev = nvkm_device_subdev(drm->nvkm, NVKM_SUBDEV_CLK, 0);
	struct nvkm_clk *base = nvkm_clk(subdev);

	lockdep_assert_held(&gdevfreq->lock);
	if (gk20a_devfreq_is_off(drm, gdevfreq))
		return gdevfreq->cur_freq;

	return nvkm_clk_read(base, nv_clk_src_gpc) * GK20A_CLK_GPC_MDIV;
}

static int gk20a_devfreq_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);

	guard(mutex)(&gdevfreq->lock);
	*freq = gk20a_devfreq_read_freq(dev, gdevfreq);

	return 0;
}

static void gk20a_devfreq_reset(struct gk20a_devfreq *gdevfreq)
{
	gk20a_pmu_reset_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_BUSY);
	gk20a_pmu_reset_idle_counter(gdevfreq, PWR_PMU_IDLE_COUNTER_TOTAL);
	gk20a_pmu_clear_idle_intr_status(gdevfreq);

	gdevfreq->busy_time = 0;
	gdevfreq->total_time = 0;
	gdevfreq->time_last_update = ktime_get();
}

static int gk20a_devfreq_get_dev_status(struct device *dev,
					struct devfreq_dev_status *status)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);

	guard(mutex)(&gdevfreq->lock);
	status->current_frequency = gk20a_devfreq_read_freq(dev, gdevfreq);
	if (gk20a_devfreq_is_off(drm, gdevfreq) || gdevfreq->resuming) {
		/* No total time would ask for the highest frequency. */
		status->busy_time = 0;
		status->total_time = NSEC_PER_MSEC;
		gdevfreq->load = 0;
		return 0;
	}

	gk20a_devfreq_update_utilization(gdevfreq);

	status->busy_time = ktime_to_ns(gdevfreq->busy_time);
	status->total_time = ktime_to_ns(gdevfreq->total_time);

	gk20a_devfreq_reset(gdevfreq);

	NV_DEBUG(drm, "busy %lu total %lu %lu %% freq %lu MHz\n",
		 status->busy_time, status->total_time,
		 status->busy_time / (status->total_time / 100),
		 status->current_frequency / 1000 / 1000);

	return 0;
}

static const struct devfreq_dev_profile gk20a_devfreq_profile = {
	.timer = DEVFREQ_TIMER_DELAYED,
	.polling_ms = 50,
	.target = gk20a_devfreq_target,
	.get_cur_freq = gk20a_devfreq_get_cur_freq,
	.get_dev_status = gk20a_devfreq_get_dev_status,
};

static void gk20a_devfreq_remove_opps(struct gk20a_devfreq *gdevfreq)
{
	while (gdevfreq->nr_opps) {
		struct dev_pm_opp *opp = gdevfreq->opps[--gdevfreq->nr_opps];

		gdevfreq->opps[gdevfreq->nr_opps] = NULL;
		dev_pm_opp_remove_owned(opp);
	}
}

int gk20a_devfreq_init(struct nvkm_clk *base, struct gk20a_devfreq **gdevfreq)
{
	struct nvkm_device *device = base->subdev.device;
	struct nouveau_drm *drm = dev_get_drvdata(device->dev);
	struct nvkm_device_tegra *tdev = device->func->tegra(device);
	struct nvkm_pstate *pstates = base->func->pstates;
	int nr_pstates = base->func->nr_pstates;
	struct gk20a_devfreq *new_gdevfreq;
	struct dev_pm_opp *opp;
	unsigned long freq;
	int i, ret;

	/* The GPU has lost the counter setup with its power. */
	if (*gdevfreq) {
		gk20a_pmu_init_perfmon_counter(*gdevfreq);
		gk20a_devfreq_reset(*gdevfreq);
		return 0;
	}
	if (!drm || !pstates || nr_pstates <= 0)
		return -EINVAL;

	new_gdevfreq = drmm_kzalloc(drm->dev, sizeof(struct gk20a_devfreq), GFP_KERNEL);
	if (!new_gdevfreq)
		return -ENOMEM;

	new_gdevfreq->opps = drmm_kcalloc(drm->dev, (size_t)nr_pstates,
					  sizeof(*new_gdevfreq->opps), GFP_KERNEL);
	if (!new_gdevfreq->opps)
		return -ENOMEM;
	mutex_init(&new_gdevfreq->lock);
	new_gdevfreq->profile = gk20a_devfreq_profile;
	new_gdevfreq->regs = tdev->regs;

	new_gdevfreq->icc_read = devm_of_icc_get(device->dev, "read");
	new_gdevfreq->icc_write = devm_of_icc_get(device->dev, "write");
	if (IS_ERR(new_gdevfreq->icc_read) || IS_ERR(new_gdevfreq->icc_write)) {
		nvkm_warn(&base->subdev, "no memory bandwidth requests: %pe\n",
			  IS_ERR(new_gdevfreq->icc_read) ? new_gdevfreq->icc_read :
							   new_gdevfreq->icc_write);
		new_gdevfreq->icc_read = NULL;
		new_gdevfreq->icc_write = NULL;
	}

	ret = nvkm_clk_read(base, nv_clk_src_gpc);
	if (ret <= 0)
		return ret ? ret : -EINVAL;
	if (check_mul_overflow((unsigned long)ret, (unsigned long)GK20A_CLK_GPC_MDIV,
			       &new_gdevfreq->profile.initial_freq))
		return -ERANGE;
	new_gdevfreq->cur_freq = new_gdevfreq->profile.initial_freq;

	for (i = 0; i < nr_pstates; i++) {
		if (check_mul_overflow((unsigned long)pstates[i].base.domain[nv_clk_src_gpc],
				       (unsigned long)GK20A_CLK_GPC_MDIV, &freq) || !freq) {
			ret = -ERANGE;
			goto fail_opps;
		}
		/* The core either creates this token atomically or rejects a duplicate. */
		opp = dev_pm_opp_add_owned(device->dev, freq);
		if (IS_ERR(opp)) {
			ret = PTR_ERR(opp);
			goto fail_opps;
		}
		new_gdevfreq->opps[new_gdevfreq->nr_opps++] = opp;
	}

	gk20a_pmu_init_perfmon_counter(new_gdevfreq);
	gk20a_devfreq_reset(new_gdevfreq);

	new_gdevfreq->gov_data.upthreshold = clamp(gpu_upthreshold, 1u, 100u);
	new_gdevfreq->gov_data.downdifferential =
		clamp(gpu_downdifferential, 0u,
		      new_gdevfreq->gov_data.upthreshold - 1);
	new_gdevfreq->profile.polling_ms = clamp(gpu_polling_ms, 10u, 1000u);

	/* Governor START may schedule a callback before add_device returns. */
	*gdevfreq = new_gdevfreq;
	new_gdevfreq->devfreq = devm_devfreq_add_device(device->dev,
							&new_gdevfreq->profile,
							DEVFREQ_GOV_SIMPLE_ONDEMAND,
							&new_gdevfreq->gov_data);
	if (IS_ERR(new_gdevfreq->devfreq)) {
		ret = PTR_ERR(new_gdevfreq->devfreq);
		/* The devfreq core has stopped any START work before returning. */
		*gdevfreq = NULL;
		goto fail_opps;
	}

#ifndef NVIF_CHAN_DIAG_NOCOOL
	new_gdevfreq->cooling =
		of_devfreq_cooling_register(device->dev->of_node,
					    new_gdevfreq->devfreq);
	if (IS_ERR(new_gdevfreq->cooling))
		new_gdevfreq->cooling = NULL;
#endif

	return 0;
fail_opps:
	gk20a_devfreq_remove_opps(new_gdevfreq);
	return ret;
}

void gk20a_devfreq_fini(struct nvkm_device *device)
{
	struct nvkm_subdev *subdev;
	struct nvkm_clk *base;
	struct gk20a_devfreq *gdevfreq;

	if (!device || !device->func->tegra)
		return;

	subdev = nvkm_device_subdev(device, NVKM_SUBDEV_CLK, 0);
	if (!subdev)
		return;
	base = nvkm_clk(subdev);

	if (device->chipset == 0x13b)
		gdevfreq = gp10b_clk(base)->devfreq;
	else
		gdevfreq = gk20a_clk(base)->devfreq;
	if (!gdevfreq || IS_ERR_OR_NULL(gdevfreq->devfreq))
		return;

#ifndef NVIF_CHAN_DIAG_NOCOOL
	/* Keep the callback lookup valid until the governor has drained work. */
	if (gdevfreq->cooling) {
		devfreq_cooling_unregister(gdevfreq->cooling);
		gdevfreq->cooling = NULL;
	}
#endif
	devm_devfreq_remove_device(device->dev, gdevfreq->devfreq);
	gdevfreq->devfreq = NULL;
	gk20a_devfreq_remove_opps(gdevfreq);
}

int gk20a_devfreq_resume(struct device *dev)
{
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);
	int ret;

	if (!gdevfreq || !gdevfreq->devfreq)
		return 0;

	scoped_guard(mutex, &gdevfreq->lock) {
		gdevfreq->off = false;
		gdevfreq->resuming = true;
	}

	/* The clock restarts at its lowest rate. The limits may ask for more. */
	scoped_guard(mutex, &gdevfreq->devfreq->lock)
		ret = update_devfreq(gdevfreq->devfreq);
	if (ret)
		dev_warn(dev, "failed to restore the GPU clock: %d\n", ret);

	scoped_guard(mutex, &gdevfreq->lock)
		gdevfreq->resuming = false;

	return devfreq_resume_device(gdevfreq->devfreq);
}

int gk20a_devfreq_suspend(struct device *dev)
{
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);
	int ret;

	if (!gdevfreq || !gdevfreq->devfreq)
		return 0;

	ret = devfreq_suspend_device(gdevfreq->devfreq);
	if (ret)
		return ret;

	guard(mutex)(&gdevfreq->lock);
	gdevfreq->off = true;
	gdevfreq->load = 0;
	icc_set_bw(gdevfreq->icc_read, 0, 0);
	icc_set_bw(gdevfreq->icc_write, 0, 0);
	gdevfreq->kbps = 0;

	return 0;
}
