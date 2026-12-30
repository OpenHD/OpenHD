/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/* RK3566 RKVENC v1. The last slice always belongs to normal frame completion. */
#ifndef MPP_VEPU541_SLICE_H
#define MPP_VEPU541_SLICE_H

#define VEPU541_ID 0x50600311
#define VEPU541_SLICE BIT(3)
#define VEPU541_FIFO BIT(30)
#define VEPU541_FLUSH BIT(13)

struct vepu541_slice {
	u32 bytes;
	bool consumed;
};

/* MppDevPollCfg with one MppDevPollEncSliceInfo. */
struct vepu541_poll {
	s32 type, ret, capacity, count;
	u32 info;
};

static bool vepu541_enabled(struct mpp_task *t)
{
	return t->hw_info->hw_id == VEPU541_ID &&
	       !(t->reg[13] & BIT(0)) && (t->reg[13] & VEPU541_FIFO) &&
	       (t->reg[4] & VEPU541_SLICE) &&
	       (t->reg[87] & (VEPU541_FLUSH | 3)) == (VEPU541_FLUSH | 3);
}

/* Never acknowledge frame completion or errors in the slice-only path.
 * Retain the task reference, IOMMU mappings and original timeout until EOI.
 * Consume ST_SLEN once. Coalesced completions use the normal frame path.
 */
static bool vepu541_slice_irq(struct mpp_dev *mpp, struct mpp_task *t,
			     struct vepu541_slice *s)
{
	void __iomem *base = mpp->reg_base;
	u32 count, bytes = 0;

	if (!s || readl(base + 0x1c) != VEPU541_SLICE || !vepu541_enabled(t))
		return false;

	count = readl(base + 0x23c) & 0x3f;
	if (count)
		bytes = readl(base + 0x240) & GENMASK(24, 0);
	writel(VEPU541_SLICE, base + 0x18);
	if (count == 1 && bytes && !READ_ONCE(s->bytes) &&
	    !test_bit(TASK_STATE_HANDLE, &t->state)) {
		smp_store_release(&s->bytes, bytes);
		wake_up(&t->wait);
	}
	return true;
}

/* Return true only if a partial result has been copied. Keep the pending
 * task queued. All terminal paths still go through the stock result handler.
 * Caller holds session->pending_lock while accessing the pending task.
 */
static bool vepu541_poll_first(struct mpp_task *t, struct vepu541_slice *s,
			       struct vepu541_poll *out)
{
	if (!s || !vepu541_enabled(t) || s->consumed)
		return false;
	if (!wait_event_timeout(t->wait,
			smp_load_acquire(&s->bytes) ||
			test_bit(TASK_STATE_DONE, &t->state),
			msecs_to_jiffies(MPP_WORK_TIMEOUT_DELAY)))
		return false;
	if (test_bit(TASK_STATE_HANDLE, &t->state) || !smp_load_acquire(&s->bytes))
		return false;
	out->info = READ_ONCE(s->bytes);
	s->consumed = true;
	return true;
}
#endif
