// SPDX-License-Identifier: MIT
#include <linux/clk.h>
#include <linux/devfreq-governor.h>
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

/* Parameters of the governor, loads are in per mille */
#define GK20A_GOV_NAME				"gk20a_load"
#define GK20A_GOV_LOAD_SATURATED		920U
#define GK20A_GOV_DOWN_POLLS			4U
#define GK20A_GOV_IDLE_POLLS			5U
#define GK20A_GOV_RAMP_FREQ			468000000UL
#define GK20A_GOV_WAKE_US			4000U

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

	/** @saturated: Number of polls in a row with a saturated GPU. */
	u32 saturated;

	/** @low_polls: Number of polls in a row that asked for a lower pstate. */
	u32 low_polls;

	/** @low_pstate: Highest pstate that these polls asked for. */
	int low_pstate;

	/** @idle_polls: Number of polls in a row without any load. */
	u32 idle_polls;

	/** @idle: The next submission has to restart the polling. */
	atomic_t idle;

	/** @wake_work: Restarts the polling, disabled unless @wake_enabled. */
	struct work_struct wake_work;

	/** @wake_enabled: The governor runs and is not suspended. */
	bool wake_enabled;
};

/*
 * Runtime-tunable GPU devfreq parameters. gpu_target_load is used by the
 * default governor, gpu_upthreshold and gpu_downdifferential only have an
 * effect with simple_ondemand, which can be selected in sysfs.
 */
static unsigned int gpu_polling_ms = 16;
module_param_named(gpu_polling_ms, gpu_polling_ms, uint, 0644);
MODULE_PARM_DESC(gpu_polling_ms, "GPU devfreq polling interval in ms for all governors, 10 to 1000 (default 16)");

static unsigned int gpu_target_load = 70;
module_param_named(gpu_target_load, gpu_target_load, uint, 0644);
MODULE_PARM_DESC(gpu_target_load, "GPU load in percent that gk20a_load chooses the clock for, 10 to 90, lower is faster (default 70)");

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
	struct nvkm_clk *base;

	if (!subdev)
		return NULL;
	base = nvkm_clk(subdev);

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

/* Returns the lowest pstate that runs at least at @freq, or the highest one. */
static int gk20a_devfreq_pstate(struct nvkm_clk *base, unsigned long freq)
{
	const struct nvkm_pstate *pstates = base->func->pstates;
	int i;

	for (i = 0; i < base->func->nr_pstates - 1; i++)
		if (pstates[i].base.domain[nv_clk_src_gpc] * GK20A_CLK_GPC_MDIV >= freq)
			break;

	return i;
}

static int gk20a_devfreq_target(struct device *dev, unsigned long *freq,
				u32 flags)
{
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct nvkm_subdev *subdev = nvkm_device_subdev(drm->nvkm, NVKM_SUBDEV_CLK, 0);
	struct nvkm_clk *base = nvkm_clk(subdev);
	struct nvkm_pstate *pstates = base->func->pstates;
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);
	int i = gk20a_devfreq_pstate(base, *freq);
	int ret;

	guard(mutex)(&gdevfreq->lock);
	if (gk20a_devfreq_is_off(drm, gdevfreq)) {
		*freq = gdevfreq->cur_freq;
		return 0;
	}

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

/*
 * Chooses the lowest clock at which the work of the last poll would have kept
 * the GPU busy for gpu_target_load percent of the time. Voltage and energy per
 * frame rise with the clock, so running faster than the frame rate needs is a
 * waste.
 *
 * The clock rises at once, but only falls after a few polls, because a frame
 * can end up in either of two polls. Without any load the polling stops, until
 * the next submission calls gk20a_devfreq_busy().
 */
static int gk20a_gov_get_target_freq(struct devfreq *devfreq, unsigned long *freq)
{
	struct device *dev = devfreq->dev.parent;
	struct nouveau_drm *drm = dev_get_drvdata(dev);
	struct nvkm_clk *base = nvkm_clk(nvkm_device_subdev(drm->nvkm, NVKM_SUBDEV_CLK, 0));
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);
	int cur = clamp(base->pstate, 0, base->func->nr_pstates - 1);
	unsigned long cur_freq;
	int want, ret;

	ret = devfreq_update_stats(devfreq);
	if (ret)
		return ret;

	cur_freq = base->func->pstates[cur].base.domain[nv_clk_src_gpc] * GK20A_CLK_GPC_MDIV;

	if (gdevfreq->load >= GK20A_GOV_LOAD_SATURATED) {
		/* The GPU could need any higher clock. */
		if (gdevfreq->saturated++)
			want = base->func->nr_pstates - 1;
		else
			want = gk20a_devfreq_pstate(base, max(cur_freq / 2 * 3,
							      GK20A_GOV_RAMP_FREQ));
	} else {
		u32 target = clamp(gpu_target_load, 10u, 90u) * 10;

		gdevfreq->saturated = 0;
		want = gk20a_devfreq_pstate(base, div_u64((u64)cur_freq * gdevfreq->load,
							  target));
	}

	if (want >= cur) {
		gdevfreq->low_polls = 0;
		gdevfreq->low_pstate = 0;
	} else {
		gdevfreq->low_pstate = max(gdevfreq->low_pstate, want);
		if (++gdevfreq->low_polls < GK20A_GOV_DOWN_POLLS) {
			want = cur;
		} else {
			want = gdevfreq->low_pstate;
			gdevfreq->low_polls = 0;
			gdevfreq->low_pstate = 0;
		}
	}

	if (gdevfreq->load) {
		gdevfreq->idle_polls = 0;
		atomic_set(&gdevfreq->idle, 0);
	} else if (++gdevfreq->idle_polls > GK20A_GOV_IDLE_POLLS) {
		/*
		 * Any submission since the last poll has cleared the flag. A
		 * later one queues the work, which waits for devfreq->lock.
		 */
		if (atomic_read(&gdevfreq->idle)) {
			devfreq->stop_polling = true;
			want = 0;
		} else {
			atomic_set(&gdevfreq->idle, 1);
		}
	}

	*freq = base->func->pstates[want].base.domain[nv_clk_src_gpc] * GK20A_CLK_GPC_MDIV;

	return 0;
}

/* Forget the polls from before the governor was stopped or suspended. */
static void gk20a_gov_reset(struct gk20a_devfreq *gdevfreq)
{
	gdevfreq->saturated = 0;
	gdevfreq->low_polls = 0;
	gdevfreq->low_pstate = 0;
	gdevfreq->idle_polls = 0;
	atomic_set(&gdevfreq->idle, 0);
}

/*
 * A submission can queue the work at any time. While it is disabled, this does
 * nothing, so the polling can't restart behind the back of the devfreq core.
 * The core can switch the governor while it is suspended, so the events don't
 * always come in pairs.
 */
static void gk20a_gov_enable_wake(struct gk20a_devfreq *gdevfreq, bool enable)
{
	if (gdevfreq->wake_enabled == enable)
		return;
	gdevfreq->wake_enabled = enable;

	if (enable)
		enable_work(&gdevfreq->wake_work);
	else
		disable_work_sync(&gdevfreq->wake_work);
}

static int gk20a_gov_event_handler(struct devfreq *devfreq, unsigned int event, void *data)
{
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(devfreq->dev.parent);

	switch (event) {
	case DEVFREQ_GOV_START:
		/* The work can run before devfreq_add_device() returns. */
		gdevfreq->devfreq = devfreq;
		gk20a_gov_reset(gdevfreq);
		gk20a_gov_enable_wake(gdevfreq, true);
		devfreq_monitor_start(devfreq);
		break;
	case DEVFREQ_GOV_STOP:
		gk20a_gov_enable_wake(gdevfreq, false);
		devfreq_monitor_stop(devfreq);
		/* This isn't done if the governor has stopped the polling. */
		cancel_delayed_work_sync(&devfreq->work);
		break;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		devfreq_update_interval(devfreq, data);
		break;
	case DEVFREQ_GOV_SUSPEND:
		gk20a_gov_enable_wake(gdevfreq, false);
		devfreq_monitor_suspend(devfreq);
		break;
	case DEVFREQ_GOV_RESUME:
		gk20a_gov_reset(gdevfreq);
		gk20a_gov_enable_wake(gdevfreq, true);
		devfreq_monitor_resume(devfreq);
		break;
	}

	return 0;
}

static struct devfreq_governor gk20a_governor = {
	.name = GK20A_GOV_NAME,
	.attrs = DEVFREQ_GOV_ATTR_POLLING_INTERVAL | DEVFREQ_GOV_ATTR_TIMER,
	.get_target_freq = gk20a_gov_get_target_freq,
	.event_handler = gk20a_gov_event_handler,
};

static void gk20a_devfreq_wake_work(struct work_struct *work)
{
	struct gk20a_devfreq *gdevfreq = container_of(work, struct gk20a_devfreq, wake_work);
	struct devfreq *devfreq = gdevfreq->devfreq;

	/* Does nothing if the polling had not stopped yet. */
	devfreq_monitor_resume(devfreq);

	/*
	 * The clock is at its minimum. Don't wait for the first poll with
	 * raising it if the GPU takes longer than a moment.
	 */
	mutex_lock(&devfreq->lock);
	devfreq_update_stats(devfreq);
	gdevfreq->idle_polls = 0;
	mutex_unlock(&devfreq->lock);

	usleep_range(GK20A_GOV_WAKE_US, GK20A_GOV_WAKE_US + 500);

	mutex_lock(&devfreq->lock);
	update_devfreq(devfreq);
	mutex_unlock(&devfreq->lock);
}

/* Called for every submission. */
void gk20a_devfreq_busy(struct device *dev)
{
	struct gk20a_devfreq *gdevfreq = dev_to_gk20a_devfreq(dev);

	if (gdevfreq && atomic_read(&gdevfreq->idle) && atomic_xchg(&gdevfreq->idle, 0))
		queue_work(system_highpri_wq, &gdevfreq->wake_work);
}

static const struct devfreq_dev_profile gk20a_devfreq_profile = {
	.timer = DEVFREQ_TIMER_DELAYED,
	.polling_ms = 16,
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
	const char *governor = GK20A_GOV_NAME;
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
	INIT_WORK(&new_gdevfreq->wake_work, gk20a_devfreq_wake_work);
	disable_work(&new_gdevfreq->wake_work);

	ret = devm_devfreq_add_governor(device->dev, &gk20a_governor);
	if (ret) {
		nvkm_warn(&base->subdev, "no %s governor: %d\n", governor, ret);
		governor = DEVFREQ_GOV_SIMPLE_ONDEMAND;
	}

	/* Governor START may schedule a callback before add_device returns. */
	*gdevfreq = new_gdevfreq;
	new_gdevfreq->devfreq = devm_devfreq_add_device(device->dev,
							&new_gdevfreq->profile,
							governor,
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
