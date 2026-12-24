/* SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2025, NVIDIA CORPORATION. All rights reserved.
 */
#include <nvif/chan.h>
#include <linux/ktime.h>
#include <linux/wait.h>

#define NVIF_CHAN_WAIT_TIMEOUT_NS 1000000000ULL
#define NVIF_CHAN_WAIT_SLICE_NS   10000000ULL
#define NVIF_CHAN_WAIT_POLL_NS    100000ULL

static int
nvif_chan_wait_arm(struct nvif_chan *chan, bool *armed, bool *event)
{
	int ret;

	if (*armed)
		return 0;
	if (chan->wait_arm) {
		ret = chan->wait_arm(chan);
		if (ret < 0)
			return ret;
		*event = ret == 0;
	} else {
		*event = false;
	}
	*armed = true;
	return 0;
}

static u64
nvif_chan_wait_slice(bool event)
{
	return event ? NVIF_CHAN_WAIT_SLICE_NS : NVIF_CHAN_WAIT_POLL_NS;
}

static void
nvif_chan_wait_disarm(struct nvif_chan *chan, bool armed)
{
	if (armed && chan->wait_disarm)
		chan->wait_disarm(chan);
}

static bool
nvif_chan_wait_cancelled(struct nvif_chan *chan)
{
	return chan->wait_cancelled && chan->wait_cancelled(chan);
}

void
nvif_chan_wake(struct nvif_chan *chan)
{
	wake_up_all(&chan->wait);
}

static bool
nvif_chan_dma_ready(struct nvif_chan *chan, u32 cur, u32 nr, u32 *free)
{
	u32 get = chan->func->push.read_get(chan);

	if (get <= cur) {
		*free = 0;
		return true;
	}
	*free = get - cur - 1;
	return *free >= nr;
}

static bool
nvif_chan_gpfifo_ready(struct nvif_chan *chan, u32 gpfifo_nr)
{
	if (chan->gpfifo.free < gpfifo_nr) {
		chan->gpfifo.free = chan->func->gpfifo.read_get(chan) -
				    chan->gpfifo.cur - 1;
		if (chan->gpfifo.free < 0)
			chan->gpfifo.free += chan->gpfifo.max + 1;
	}

	return chan->gpfifo.free >= gpfifo_nr;
}

static void
nvif_chan_gpfifo_push_kick(struct nvif_push *push)
{
	struct nvif_chan *chan = container_of(push, typeof(*chan), push);
	u32 put = push->bgn - (u32 *)chan->push.mem.object.map.ptr;
	u32 cnt;

	if (chan->func->gpfifo.post) {
		if (push->end - push->cur < chan->func->gpfifo.post_size)
			push->end = push->cur + chan->func->gpfifo.post_size;

		WARN_ON(nvif_chan_gpfifo_post(chan));
	}

	cnt = push->cur - push->bgn;

	chan->func->gpfifo.push(chan, true, chan->push.addr + (put << 2), cnt << 2, false);
	chan->func->gpfifo.kick(chan);
}

static int
nvif_chan_gpfifo_push_wait(struct nvif_push *push, u32 push_nr)
{
	struct nvif_chan *chan = container_of(push, typeof(*chan), push);

	return nvif_chan_gpfifo_wait(chan, 1, push_nr);
}

int
nvif_chan_gpfifo_post(struct nvif_chan *chan)
{
	struct nvif_push *push = &chan->push;
	const u32 *map = push->mem.object.map.ptr;
	u32 pbptr, gpptr;
	int ret;

	if (!chan->func->gpfifo.post)
		return 0;

	/*
	 * Reserve push-buffer space before taking the completion payload.
	 * If the buffer is full, PUSH_WAIT() may submit the pending buffer
	 * and wrap push->cur (nvif_chan_dma_wait()); nvif_chan_gpfifo_push_kick()
	 * may also advance gpfifo.cur.  Computing pbptr/gpptr before that
	 * would publish a completion pointing at the old segment and the
	 * wrong GPFIFO slot.
	 */
	ret = PUSH_WAIT(push, chan->func->gpfifo.post_size);
	if (ret)
		return ret;

	pbptr = (push->cur - map) + chan->func->gpfifo.post_size;
	gpptr = (chan->gpfifo.cur + 1) & chan->gpfifo.max;

	return chan->func->gpfifo.post(chan, gpptr, pbptr);
}

void
nvif_chan_gpfifo_push(struct nvif_chan *chan, u64 addr, u32 size, bool no_prefetch)
{
	chan->func->gpfifo.push(chan, false, addr, size, no_prefetch);
}

int
nvif_chan_gpfifo_wait(struct nvif_chan *chan, u32 gpfifo_nr, u32 push_nr)
{
	struct nvif_push *push = &chan->push;
	u64 deadline = ktime_get_ns() + NVIF_CHAN_WAIT_TIMEOUT_NS;
	bool armed = false;
	bool event = false;
	int ret = 0;

	if (gpfifo_nr) {
		/* Account for pushbuf space needed by nvif_chan_gpfifo_post(),
		 * if used after pushing userspace GPFIFO entries.
		 */
		if (chan->func->gpfifo.post)
			push_nr += chan->func->gpfifo.post_size;
	}

	/* Account for the GPFIFO entry needed to submit pushbuf. */
	if (push_nr)
		gpfifo_nr++;

	/* Wait for space in main push buffer. */
	if (push->cur + push_nr > push->end) {
		ret = nvif_chan_dma_wait(chan, push_nr);
		if (ret)
			return ret;
	}

	/* Wait for GPFIFO space. */
	while (!nvif_chan_gpfifo_ready(chan, gpfifo_nr)) {
		u64 now, slice;

		if (nvif_chan_wait_cancelled(chan)) {
			ret = -ENODEV;
			break;
		}
		now = ktime_get_ns();
		if (now >= deadline) {
			ret = -ETIMEDOUT;
			break;
		}

		ret = nvif_chan_wait_arm(chan, &armed, &event);
		if (ret)
			break;

		slice = min_t(u64, deadline - now, nvif_chan_wait_slice(event));
		wait_event_hrtimeout(chan->wait,
				     nvif_chan_gpfifo_ready(chan, gpfifo_nr) ||
				     nvif_chan_wait_cancelled(chan),
				     ns_to_ktime(slice));
	}

	nvif_chan_wait_disarm(chan, armed);
	return ret;
}

void
nvif_chan_gpfifo_ctor(const struct nvif_chan_func *func, void *userd, void *gpfifo, u32 gpfifo_size,
		      void *push, u64 push_addr, u32 push_size, struct nvif_chan *chan)
{
	chan->func = func;

	chan->userd.map.ptr = userd;

	chan->gpfifo.map.ptr = gpfifo;
	chan->gpfifo.max = (gpfifo_size >> 3) - 1;
	chan->gpfifo.free = chan->gpfifo.max;

	chan->push.mem.object.map.ptr = push;
	chan->push.wait = nvif_chan_gpfifo_push_wait;
	chan->push.kick = nvif_chan_gpfifo_push_kick;
	chan->push.addr = push_addr;
	chan->push.hw.max = push_size >> 2;
	chan->push.bgn = chan->push.cur = chan->push.end = push;

	init_waitqueue_head(&chan->wait);
	chan->wait_arm = NULL;
	chan->wait_disarm = NULL;
	chan->wait_cancelled = NULL;
}

int
nvif_chan_dma_wait(struct nvif_chan *chan, u32 nr)
{
	struct nvif_push *push = &chan->push;
	u32 cur = push->cur - (u32 *)push->mem.object.map.ptr;
	u32 free;
	u64 deadline = ktime_get_ns() + NVIF_CHAN_WAIT_TIMEOUT_NS;
	bool armed = false;
	bool event = false;
	u32 get;
	int ret = 0;

	nr += chan->func->gpfifo.post_size;

	do {
		u64 now;

		get = chan->func->push.read_get(chan);

		if (get <= cur) {
			free = push->hw.max - cur;
			if (free >= nr)
				break;

			PUSH_KICK(push);

			while (get == 0) {
				u64 slice;

				if (nvif_chan_wait_cancelled(chan)) {
					ret = -ENODEV;
					goto out;
				}
				now = ktime_get_ns();
				if (now >= deadline) {
					ret = -ETIMEDOUT;
					goto out;
				}
				ret = nvif_chan_wait_arm(chan, &armed, &event);
				if (ret)
					goto out;
				slice = min_t(u64, deadline - now,
					      nvif_chan_wait_slice(event));
				wait_event_hrtimeout(chan->wait,
						     (get = chan->func->push.read_get(chan)) != 0 ||
						     nvif_chan_wait_cancelled(chan),
						     ns_to_ktime(slice));
			}

			cur = 0;
		}

		free = get - cur - 1;

		if (free < nr) {
			u64 slice;

			if (nvif_chan_wait_cancelled(chan)) {
				ret = -ENODEV;
				goto out;
			}
			now = ktime_get_ns();
			if (now >= deadline) {
				ret = -ETIMEDOUT;
				goto out;
			}
			ret = nvif_chan_wait_arm(chan, &armed, &event);
			if (ret)
				goto out;
			slice = min_t(u64, deadline - now,
				      nvif_chan_wait_slice(event));
			wait_event_hrtimeout(chan->wait,
					     nvif_chan_dma_ready(chan, cur, nr, &free) ||
					     nvif_chan_wait_cancelled(chan),
					     ns_to_ktime(slice));
		}
	} while (free < nr);

	push->bgn = (u32 *)push->mem.object.map.ptr + cur;
	push->cur = push->bgn;
	push->end = push->bgn + free - chan->func->gpfifo.post_size;
out:
	nvif_chan_wait_disarm(chan, armed);
	return ret;
}
