// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
// Run the actual IRQ and poll helpers with deterministic registers and waits.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t u32;
typedef int32_t s32;
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((UINT32_MAX >> (31 - (h))) & (UINT32_MAX << (l)))
#define __iomem
#define READ_ONCE(v) (v)
#define smp_store_release(p, v) (*(p) = (v))
#define smp_load_acquire(p) (*(p))
#define test_bit(bit, state) (*(state) & BIT(bit))
#define readl(p) (*(u32 *)(p))
#define writel(v, p) (*(u32 *)(p) = (v))
#define wait_event_timeout(q, condition, timeout) (!!(condition))
#define wake_up(p) (++*(p))
enum { TASK_STATE_HANDLE, TASK_STATE_DONE, MPP_CMD_POLL_HW_IRQ };
struct mpp_dev { void *reg_base; };
struct hardware { u32 hw_id; };
struct mpp_task {
	struct hardware *hw_info;
	u32 reg[88], state, wait;
};

#include "mpp_vepu511_slice.h"
#include "mpp_vepu541_slice.h"

struct mpp_request { u32 cmd, size; void *data; };
struct mpp_task_msgs { struct mpp_request *poll_req; };
struct mpp_session { struct mpp_task *pending_list; int pending_lock; };
#define xchg(p, v) __extension__ ({ __typeof__(*(p)) tmp = *(p); *(p) = (v); tmp; })
#define list_first_entry_or_null(list, type, member) (*(list))
#define mutex_lock(p) assert(++*(p) == 1)
#define mutex_unlock(p) assert(--*(p) == 0)
#define copy_from_user(dst, src, n) (memcpy(dst, src, n), 0)
#define copy_to_user(dst, src, n) (memcpy(dst, src, n), 0)

static struct vepu541_slice first;
static unsigned retired;

static struct vepu541_slice *vepu541_state(struct mpp_task *task)
{
	assert(task);
	return &first;
}

static int vepu541_finish_wait(struct mpp_session *session, struct mpp_task_msgs *msgs)
{
	assert(!session->pending_lock && !msgs->poll_req);
	retired++;
	return session->pending_list ? 0 : -EIO;
}

#include "mpp_vepu541_poll.h"

int main(void)
{
	u32 regs[0x244 / 4] = { 0 };
	struct hardware hw = { VEPU541_ID };
	struct mpp_dev dev = { regs };
	struct mpp_task task = { .hw_info = &hw };
	struct mpp_session session = { .pending_list = &task };
	struct vepu541_poll reply = { .capacity = 1 };
	struct mpp_request req = { MPP_CMD_POLL_HW_IRQ, sizeof(reply), &reply };
	struct mpp_task_msgs msgs = { &req };
	unsigned i;

	_Static_assert(sizeof(reply) == 20, "MPP ABI");
	task.reg[4] = VEPU541_SLICE;
	task.reg[13] = VEPU541_FIFO;
	task.reg[87] = VEPU541_FLUSH | 3;
	regs[0x23c / 4] = 1;
	regs[0x240 / 4] = 1234;
	// Shared IRQ, coalesced frame end and errors belong to the stock handler.
	for (i = 0; i < 16; ++i) {
		if (i == VEPU541_SLICE) continue;
		regs[7] = i;
		assert(!vepu541_slice_irq(&dev, &task, &first));
	}
	regs[7] = VEPU541_SLICE;
	hw.hw_id++;
	assert(!vepu541_slice_irq(&dev, &task, &first));
	hw.hw_id--;
	task.reg[13] |= 1; // HEVC
	assert(!vepu541_slice_irq(&dev, &task, &first));
	task.reg[13] = 0;
	assert(!vepu541_slice_irq(&dev, &task, &first));
	task.reg[13] = VEPU541_FIFO;
	assert(!regs[6] && !task.wait && !first.bytes);
	assert(vepu541_slice_irq(&dev, &task, &first));
	assert(regs[6] == VEPU541_SLICE && task.wait == 1 && !task.state);
	regs[0x240 / 4] = 987;
	assert(vepu541_slice_irq(&dev, &task, &first));
	assert(task.wait == 1 && first.bytes == 1234);
	assert(!vepu541_wait(&session, &msgs));
	assert(!retired && first.consumed && reply.info == 1234 && reply.count == 1);
	assert(!vepu541_wait(&session, &msgs) && retired == 1);
	// A terminal IRQ wins if the consumer has not polled the partial result.
	first.consumed = false;
	task.state = BIT(TASK_STATE_HANDLE) | BIT(TASK_STATE_DONE);
	msgs.poll_req = &req;
	assert(!vepu541_wait(&session, &msgs) && retired == 2);
	assert(reply.info == BIT(31) && !first.consumed);
	task.state = 0;
	first.bytes = 0;
	regs[0x23c / 4] = 0;
	assert(vepu541_slice_irq(&dev, &task, &first) && !first.bytes);
	msgs.poll_req = &req;
	assert(!vepu541_wait(&session, &msgs) && retired == 3);
	msgs.poll_req = &req;
	req.size--;
	reply.info = 42;
	assert(!vepu541_wait(&session, &msgs) && retired == 4 && reply.info == 42);
	req.size++;
	session.pending_list = NULL;
	msgs.poll_req = &req;
	assert(vepu541_wait(&session, &msgs) == -EIO && reply.ret == -EIO);
	for (i = 0; i < 4; ++i) {
		u32 raw = (i << 30) | 76543;
		u32 queued = vepu511_swap_flags(raw);
		assert(!!(queued & BIT(31)) == !!(raw & BIT(30)));
		assert(vepu511_swap_flags(queued) == raw);
	}
	assert(vepu511_swap_flags(BIT(31)) == BIT(30)); // synthetic EOI
	return 0;
}
