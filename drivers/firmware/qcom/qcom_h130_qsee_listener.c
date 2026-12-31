// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/wait.h>

#include "qcom_h130_qsee_listener.h"
#include "qcom_h130_qsee_shared.h"
#include "qcom_qseecom_response.h"

/**
 * qsee_listener_decode_response() - classify an H130 QSEE transaction response
 * @scm_status: result of executing the authorized transport's call
 * @response: return registers when @scm_status is zero
 * @event: classified event, updated on successful decode
 *
 * A request identifies the listener which firmware wants to run. The
 * transport must validate that it owns the listener and synchronize the
 * buffer for CPU access before dispatch. A blocked event identifies an
 * occupied listener and leaves its buffer under existing ownership. The
 * session field is an opaque continuation value for the same transaction.
 * Terminal results carry no listener ownership change.
 *
 * Return: 0 for a recognized event, including firmware failure, or a negative
 * error if the call failed or the response cannot be classified.
 */
int qsee_listener_decode_response(int scm_status,
				  const struct qcom_scm_qseecom_resp *response,
				  struct qsee_listener_event *event)
{
	struct qsee_listener_event decoded = {};

	if (scm_status)
		return scm_status < 0 ? scm_status : -EPROTO;
	if (!response || !event)
		return -EINVAL;

	switch (response->result) {
	case QSEECOM_RESULT_SUCCESS:
		decoded.type = QSEE_LISTENER_EVENT_DONE;
		break;
	case QSEECOM_RESULT_FAILURE:
	case U64_MAX:
		/* Downstream stores the result in an unsigned 32-bit field. */
		decoded.type = QSEE_LISTENER_EVENT_FIRMWARE_ERROR;
		break;
	case QSEECOM_RESULT_INCOMPLETE:
		if (response->data > U32_MAX)
			return -EPROTO;
		decoded.type = QSEE_LISTENER_EVENT_REQUEST;
		decoded.listener_id = response->data;
		break;
	case QSEECOM_RESULT_BLOCKED_ON_LISTENER:
		if (response->data > U32_MAX || response->resp_type > U32_MAX)
			return -EPROTO;
		decoded.type = QSEE_LISTENER_EVENT_BLOCKED;
		decoded.listener_id = response->data;
		decoded.session = response->resp_type;
		break;
	default:
		return -EPROTO;
	}

	*event = decoded;
	return 0;
}

enum qsee_listener_registration {
	QSEE_LISTENER_PENDING,
	QSEE_LISTENER_REGISTERED,
	QSEE_LISTENER_STOPPED,
};

enum qsee_listener_request_state {
	QSEE_REQUEST_QUEUED,
	QSEE_REQUEST_CLAIMED,
	QSEE_REQUEST_REPLIED,
	QSEE_REQUEST_CONSUMED,
	QSEE_REQUEST_CANCELLED,
};

struct qsee_listener_queue {
	struct device *dev;
	struct mutex scm_lock;
	struct mutex lock;
	wait_queue_head_t wait;
	struct list_head listeners;
	struct qsee_listener *active;
	u64 ticket;
	u64 revision;
	enum qsee_listener_request_state state;
	int status;
	unsigned int reply_waiters;
	bool handler_busy;
	bool scm_poisoned;
};

struct qsee_listener {
	struct qsee_listener_queue *queue;
	struct dma_buf *buf;
	struct list_head node;
	enum qsee_listener_registration registration;
	u32 id;
	unsigned int waiters;
};

static DEFINE_MUTEX(qsee_listener_owner_lock);
static struct qsee_listener_queue *qsee_listener_owner;

static void qsee_listener_changed(struct qsee_listener_queue *queue)
{
	WRITE_ONCE(queue->revision, queue->revision + 1);
	wake_up_all(&queue->wait);
}

static long qsee_listener_wait_changed(struct qsee_listener_queue *queue, long remaining)
{
	u64 revision = queue->revision;

	mutex_unlock(&queue->lock);
	remaining = wait_event_interruptible_timeout(queue->wait,
				READ_ONCE(queue->revision) != revision, remaining);
	mutex_lock(&queue->lock);

	return remaining;
}

static struct qsee_listener *
qsee_listener_find(struct qsee_listener_queue *queue, u32 id)
{
	struct qsee_listener *listener;

	list_for_each_entry(listener, &queue->listeners, node)
		if (listener->id == id)
			return listener;

	return NULL;
}

struct qsee_listener_queue *qsee_listener_queue_create(struct device *dev)
{
	struct qsee_listener_queue *queue;

	if (!dev || !of_machine_is_compatible("eebbk,h130") ||
	    !of_device_is_compatible(dev->of_node, "qcom,scm-sm7150"))
		return ERR_PTR(-ENODEV);

	queue = kzalloc(sizeof(*queue), GFP_KERNEL);
	if (!queue)
		return ERR_PTR(-ENOMEM);

	queue->dev = get_device(dev);
	mutex_init(&queue->scm_lock);
	mutex_init(&queue->lock);
	init_waitqueue_head(&queue->wait);
	INIT_LIST_HEAD(&queue->listeners);

	mutex_lock(&qsee_listener_owner_lock);
	if (qsee_listener_owner) {
		mutex_unlock(&qsee_listener_owner_lock);
		mutex_destroy(&queue->scm_lock);
		mutex_destroy(&queue->lock);
		put_device(queue->dev);
		kfree(queue);
		return ERR_PTR(-EBUSY);
	}
	qsee_listener_owner = queue;
	mutex_unlock(&qsee_listener_owner_lock);
	return queue;
}

int qsee_listener_queue_destroy(struct qsee_listener_queue *queue)
{
	int ret;

	ret = qsee_listener_scm_lock(queue);
	if (ret)
		return ret;
	mutex_lock(&queue->lock);
	if (!list_empty(&queue->listeners) || queue->reply_waiters) {
		mutex_unlock(&queue->lock);
		qsee_listener_scm_unlock(queue);
		return -EBUSY;
	}
	mutex_unlock(&queue->lock);
	qsee_listener_scm_unlock(queue);

	mutex_lock(&qsee_listener_owner_lock);
	qsee_listener_owner = NULL;
	mutex_unlock(&qsee_listener_owner_lock);
	mutex_destroy(&queue->lock);
	mutex_destroy(&queue->scm_lock);
	put_device(queue->dev);
	kfree(queue);
	return 0;
}

int qsee_listener_scm_lock(struct qsee_listener_queue *queue)
{
	int ret = mutex_lock_interruptible(&queue->scm_lock);

	if (ret)
		return ret;
	if (queue->scm_poisoned) {
		mutex_unlock(&queue->scm_lock);
		return -ESHUTDOWN;
	}
	return 0;
}

void qsee_listener_scm_unlock(struct qsee_listener_queue *queue)
{
	mutex_unlock(&queue->scm_lock);
}

void qsee_listener_scm_poison(struct qsee_listener_queue *queue)
{
	lockdep_assert_held(&queue->scm_lock);
	queue->scm_poisoned = true;
}

struct qsee_listener *
qsee_listener_reserve(struct qsee_listener_queue *queue, u32 id, struct dma_buf *buf)
{
	struct qsee_listener *listener, *entry;

	if (IS_ERR_OR_NULL(buf) || !buf->size)
		return ERR_PTR(-EINVAL);

	listener = kzalloc(sizeof(*listener), GFP_KERNEL);
	if (!listener)
		return ERR_PTR(-ENOMEM);

	mutex_lock(&queue->lock);
	list_for_each_entry(entry, &queue->listeners, node) {
		if (entry->id == id || entry->buf == buf) {
			mutex_unlock(&queue->lock);
			kfree(listener);
			return ERR_PTR(-EEXIST);
		}
	}

	get_dma_buf(buf);
	listener->queue = queue;
	listener->buf = buf;
	listener->id = id;
	listener->registration = QSEE_LISTENER_PENDING;
	list_add_tail(&listener->node, &queue->listeners);
	mutex_unlock(&queue->lock);
	return listener;
}

int qsee_listener_confirm(struct qsee_listener *listener)
{
	struct qsee_listener_queue *queue = listener->queue;
	int ret = 0;

	mutex_lock(&queue->lock);
	if (listener->registration != QSEE_LISTENER_PENDING)
		ret = -EINVAL;
	else
		listener->registration = QSEE_LISTENER_REGISTERED;
	mutex_unlock(&queue->lock);

	return ret;
}

static void qsee_listener_cancel(struct qsee_listener_queue *queue)
{
	queue->state = QSEE_REQUEST_CANCELLED;
	qsee_listener_changed(queue);
}

void qsee_listener_stop(struct qsee_listener *listener)
{
	struct qsee_listener_queue *queue = listener->queue;

	mutex_lock(&queue->lock);
	listener->registration = QSEE_LISTENER_STOPPED;
	if (queue->active == listener)
		qsee_listener_cancel(queue);
	else
		qsee_listener_changed(queue);
	mutex_unlock(&queue->lock);
}

int qsee_listener_release(struct qsee_listener *listener)
{
	struct qsee_listener_queue *queue = listener->queue;

	mutex_lock(&queue->lock);
	if (queue->active == listener || listener->waiters ||
	    listener->registration == QSEE_LISTENER_REGISTERED) {
		mutex_unlock(&queue->lock);
		return -EBUSY;
	}
	list_del(&listener->node);
	mutex_unlock(&queue->lock);

	dma_buf_put(listener->buf);
	kfree(listener);
	return 0;
}

static int qsee_listener_dispatch_cpu(struct qsee_listener_queue *queue, u32 id,
				      u64 *ticket, bool sync)
{
	struct qsee_listener *listener;
	int ret = 0;

	if (!ticket)
		return -EINVAL;

	mutex_lock(&queue->lock);
	listener = qsee_listener_find(queue, id);
	if (!listener || listener->registration != QSEE_LISTENER_REGISTERED) {
		ret = -ENOENT;
	} else if (queue->active) {
		ret = -EBUSY;
	} else if (queue->ticket == U64_MAX) {
		ret = -EOVERFLOW;
	} else {
		if (sync) {
			ret = dma_buf_begin_cpu_access(listener->buf, DMA_BIDIRECTIONAL);
			if (ret)
				goto unlock;
		}
		queue->active = listener;
		queue->state = QSEE_REQUEST_QUEUED;
		*ticket = ++queue->ticket;
		qsee_listener_changed(queue);
	}

unlock:
	mutex_unlock(&queue->lock);

	return ret;
}

int qsee_listener_dispatch(struct qsee_listener_queue *queue, u32 id, u64 *ticket)
{
	return qsee_listener_dispatch_cpu(queue, id, ticket, false);
}

int qsee_listener_wait_request(struct qsee_listener *listener,
			       unsigned long timeout, u64 *ticket)
{
	struct qsee_listener_queue *queue = listener->queue;
	long remaining = timeout;
	int ret;

	if (!ticket || !timeout || timeout >= MAX_SCHEDULE_TIMEOUT)
		return -EINVAL;

	mutex_lock(&queue->lock);
	listener->waiters++;
	for (;;) {
		if (listener->registration != QSEE_LISTENER_REGISTERED) {
			ret = -ESHUTDOWN;
			break;
		}

		if (queue->active == listener && queue->state == QSEE_REQUEST_QUEUED) {
			queue->state = QSEE_REQUEST_CLAIMED;
			queue->handler_busy = true;
			*ticket = queue->ticket;
			ret = 0;
			break;
		}

		if (remaining <= 0) {
			ret = remaining ?: -ETIMEDOUT;
			break;
		}

		remaining = qsee_listener_wait_changed(queue, remaining);
	}
	listener->waiters--;
	mutex_unlock(&queue->lock);

	return ret;
}

int qsee_listener_complete(struct qsee_listener *listener, u64 ticket, int status)
{
	struct qsee_listener_queue *queue = listener->queue;
	int ret = 0;

	if (status > 0)
		return -EINVAL;

	mutex_lock(&queue->lock);
	if (queue->active != listener || queue->ticket != ticket) {
		ret = -ESTALE;
	} else if (!queue->handler_busy) {
		ret = -EALREADY;
	} else {
		queue->handler_busy = false;
		if (queue->state == QSEE_REQUEST_CANCELLED) {
			ret = -ECANCELED;
		} else {
			queue->status = status;
			queue->state = QSEE_REQUEST_REPLIED;
		}
		qsee_listener_changed(queue);
	}
	mutex_unlock(&queue->lock);

	return ret;
}

int qsee_listener_wait_reply(struct qsee_listener_queue *queue, u64 ticket,
			     unsigned long timeout, int *status)
{
	long remaining = timeout;
	int ret;

	if (!status || !timeout || timeout >= MAX_SCHEDULE_TIMEOUT)
		return -EINVAL;

	mutex_lock(&queue->lock);
	queue->reply_waiters++;
	for (;;) {
		if (!queue->active || queue->ticket != ticket) {
			ret = -ESTALE;
			break;
		}

		if (queue->state == QSEE_REQUEST_CANCELLED) {
			ret = -ECANCELED;
			break;
		}

		if (queue->state == QSEE_REQUEST_CONSUMED) {
			ret = -EALREADY;
			break;
		}

		if (queue->state == QSEE_REQUEST_REPLIED) {
			queue->state = QSEE_REQUEST_CONSUMED;
			*status = queue->status;
			ret = 0;
			break;
		}

		if (remaining <= 0) {
			qsee_listener_cancel(queue);
			ret = remaining ?: -ETIMEDOUT;
			break;
		}

		remaining = qsee_listener_wait_changed(queue, remaining);
	}
	queue->reply_waiters--;
	mutex_unlock(&queue->lock);

	return ret;
}

int qsee_listener_retire(struct qsee_listener_queue *queue, u64 ticket)
{
	int ret = 0;

	mutex_lock(&queue->lock);
	if (!queue->active || queue->ticket != ticket) {
		ret = -ESTALE;
	} else if (queue->handler_busy ||
		   (queue->state != QSEE_REQUEST_CONSUMED &&
		    queue->state != QSEE_REQUEST_CANCELLED)) {
		ret = -EBUSY;
	} else {
		queue->active = NULL;
		qsee_listener_changed(queue);
	}
	mutex_unlock(&queue->lock);

	return ret;
}

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_H130_ION)

#define H130_QSEE_TRANSACTION_MS	30000
#define H130_QSEE_MAX_LISTENER_STEPS	32

static unsigned long qsee_listener_remaining(unsigned long deadline)
{
	unsigned long now = jiffies;

	return time_before(now, deadline) ? deadline - now : 0;
}

static int qsee_listener_wait_available(struct qsee_listener_queue *queue, u32 id,
					unsigned long timeout)
{
	struct qsee_listener *listener;
	long remaining = timeout;
	int ret = 0;

	mutex_lock(&queue->lock);
	for (;;) {
		listener = qsee_listener_find(queue, id);
		if (!listener || listener->registration != QSEE_LISTENER_REGISTERED) {
			ret = -ENOENT;
			break;
		}
		if (!queue->active)
			break;
		if (remaining <= 0) {
			ret = remaining ?: -ETIMEDOUT;
			break;
		}
		remaining = qsee_listener_wait_changed(queue, remaining);
	}
	mutex_unlock(&queue->lock);

	return ret;
}

static int qsee_listener_app_buffer_check(struct qsee_listener_queue *queue,
					  const struct dma_buf *buf)
{
	struct qsee_listener *listener;
	int ret = 0;

	mutex_lock(&queue->lock);
	if (queue->active) {
		ret = -EBUSY;
		goto unlock;
	}
	list_for_each_entry(listener, &queue->listeners, node) {
		if (listener->buf == buf) {
			ret = -EBUSY;
			break;
		}
	}
unlock:
	mutex_unlock(&queue->lock);
	return ret;
}

static int qsee_listener_end_cpu_access(struct qsee_listener_queue *queue, u64 ticket)
{
	int ret;

	mutex_lock(&queue->lock);
	if (!queue->active || queue->ticket != ticket)
		ret = -ESTALE;
	else if (queue->handler_busy ||
		 (queue->state != QSEE_REQUEST_CONSUMED &&
		  queue->state != QSEE_REQUEST_CANCELLED))
		ret = -EBUSY;
	else
		ret = dma_buf_end_cpu_access(queue->active->buf, DMA_BIDIRECTIONAL);
	mutex_unlock(&queue->lock);

	return ret;
}

static int qsee_listener_prepare_reply(struct qsee_listener_queue *queue, u32 id,
				       unsigned long timeout, u64 *ticket, int *error)
{
	int status, ret;

	/* A cancelled app may still receive a fresh firmware listener request. */
	if (*error)
		return qsee_listener_wait_available(queue, id, timeout);

	ret = qsee_listener_dispatch_cpu(queue, id, ticket, true);
	if (ret)
		return ret;

	ret = qsee_listener_wait_reply(queue, *ticket, timeout, &status);
	*error = ret ?: status;
	if (*error == -ERESTARTSYS)
		*error = -EINTR;

	/* A cancelled ticket still belongs to a handler until COMPLETE. */
	return qsee_listener_end_cpu_access(queue, *ticket);
}

int qsee_listener_keymaster_transact(struct qsee_listener_queue *queue,
				    struct qcom_h130_qsee_listener_scm *scm,
				    struct qcom_h130_qsee_keymaster *app,
				    const struct qcom_h130_qsee_shared_pin *pin,
				    u32 window,
				    struct qcom_h130_qsee_app_range request,
				    struct qcom_h130_qsee_app_range response)
{
	struct qcom_scm_qseecom_resp reply;
	struct qsee_listener_event event;
	unsigned long deadline, remaining;
	unsigned int steps = 0;
	int error = 0, sync, ret;
	dma_addr_t addr;
	u64 ticket = 0;

	if (!queue || !qcom_scm_h130_keymaster_matches(app, scm, queue->dev))
		return -EINVAL;
	ret = qsee_listener_scm_lock(queue);
	if (ret)
		return ret;

	ret = qcom_h130_qsee_shared_pin_span(pin, queue->dev, window, &addr);
	if (ret)
		goto unlock;
	ret = qsee_listener_app_buffer_check(queue, pin->dmabuf);
	if (ret)
		goto unlock;
	/* The vendor property is published even if a worker failed to start. */
	ret = qsee_listener_wait_available(queue, 0x2000, 0);
	if (!ret)
		ret = qsee_listener_wait_available(queue, 0x3000, 0);
	if (ret) {
		dev_warn_ratelimited(queue->dev, "H130_QSEE_STORAGE not ready %d\n", ret);
		goto unlock;
	}
	ret = dma_buf_end_cpu_access(pin->dmabuf, DMA_BIDIRECTIONAL);
	if (ret)
		goto unlock;

	deadline = jiffies + msecs_to_jiffies(H130_QSEE_TRANSACTION_MS);
	ret = qcom_scm_h130_keymaster_send(app, pin, window, request, response, &reply);
	if (ret && !qcom_scm_h130_keymaster_pending(app))
		goto cpu_access;

	for (;;) {
		ret = qsee_listener_decode_response(ret, &reply, &event);
		if (ret)
			goto poison;
		if (ticket) {
			ret = qsee_listener_retire(queue, ticket);
			if (ret)
				goto poison;
			ticket = 0;
		}

		if (event.type == QSEE_LISTENER_EVENT_DONE ||
		    event.type == QSEE_LISTENER_EVENT_FIRMWARE_ERROR) {
			if (qcom_scm_h130_keymaster_pending(app)) {
				ret = qcom_scm_h130_keymaster_finish(app, &reply);
				if (ret)
					goto poison;
			}
			ret = error ?: (event.type == QSEE_LISTENER_EVENT_DONE ? 0 : -EREMOTEIO);
			goto cpu_access;
		}

		remaining = qsee_listener_remaining(deadline);
		dev_info_ratelimited(queue->dev, "H130_QSEE_CALLBACK id=%#x type=%u\n",
				     event.listener_id, event.type);
		if (!remaining || steps++ == H130_QSEE_MAX_LISTENER_STEPS) {
			ret = -ETIMEDOUT;
			goto poison;
		}

		if (event.type == QSEE_LISTENER_EVENT_BLOCKED) {
			ret = qsee_listener_wait_available(queue, event.listener_id, remaining);
			if (ret)
				goto poison;
			ret = qcom_scm_h130_listener_continue(scm, event.listener_id,
							     qcom_scm_h130_keymaster_app_id(app),
							     &reply, &reply);
		} else {
			ret = qsee_listener_prepare_reply(queue, event.listener_id, remaining,
							 &ticket, &error);
			if (ret)
				goto poison;
			ret = qcom_scm_h130_listener_reply_empty(scm, event.listener_id,
								!error, &reply);
		}
	}

poison:
	dev_warn(queue->dev, "H130_QSEE_TRANSACTION stopped error=%d steps=%u\n",
		 ret, steps);
	qsee_listener_scm_poison(queue);
	/* Userspace must not automatically restart an in-flight SEND_CMD. */
	if (ret == -ERESTARTSYS)
		ret = -EINTR;
	ret = error ?: ret;
	goto unlock;

cpu_access:
	sync = dma_buf_begin_cpu_access(pin->dmabuf, DMA_BIDIRECTIONAL);
	ret = ret ?: sync;
unlock:
	qsee_listener_scm_unlock(queue);
	return ret;
}

#endif /* CONFIG_QCOM_QSEECOM_H130_ION */

MODULE_IMPORT_NS("DMA_BUF");
