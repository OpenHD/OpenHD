/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/* Include after vepu541_state() and vepu541_finish_wait() are defined. */
static int vepu541_wait(struct mpp_session *session, struct mpp_task_msgs *msgs)
{
	struct mpp_request *req = xchg(&msgs->poll_req, NULL);
	struct vepu541_poll result;
	struct mpp_task *task;
	bool partial = false;
	int ret = 0;

	if (!req || req->cmd != MPP_CMD_POLL_HW_IRQ ||
	    req->size != sizeof(result) || !req->data ||
	    copy_from_user(&result, req->data, sizeof(result)) ||
	    result.type || result.capacity != 1)
		return vepu541_finish_wait(session, msgs);

	result.ret = 0;
	result.count = 1;
	result.info = BIT(31);
	mutex_lock(&session->pending_lock);
	task = list_first_entry_or_null(&session->pending_list, struct mpp_task,
					pending_link);
	if (task)
		partial = vepu541_poll_first(task, vepu541_state(task), &result);
	mutex_unlock(&session->pending_lock);

	if (!partial)
		ret = vepu541_finish_wait(session, msgs);
	if (ret)
		result.ret = ret;
	if (copy_to_user(req->data, &result, sizeof(result)))
		return -EFAULT;
	return ret;
}
