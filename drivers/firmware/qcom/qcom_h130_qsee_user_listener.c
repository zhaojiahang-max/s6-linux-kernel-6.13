// SPDX-License-Identifier: GPL-2.0-only

#include <linux/build_bug.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "qcom_h130_qsee_app.h"
#include "qcom_h130_qsee_listener.h"
#include "qcom_h130_qsee_scm.h"
#include "qcom_h130_qsee_user_listener.h"
#include "qcom_qseecom_response.h"

static_assert(H130_QSEE_REGISTER_LISTENER == 0xc0189701);
static_assert(H130_QSEE_UNREGISTER_LISTENER == 0x9702);
static_assert(H130_QSEE_RECEIVE_LISTENER == 0x9705);
static_assert(H130_QSEE_REPLY_LISTENER == 0x9706);
static_assert(offsetof(struct h130_qsee_listener_registration, user_base) == 8);
static_assert(offsetof(struct h130_qsee_listener_registration, len) == 16);

struct qcom_h130_qsee_user_listener {
	struct device *dev;
	struct qsee_listener_queue *queue;
	struct qcom_h130_qsee_listener_scm *scm;
	struct mutex lock;
	struct completion receiver_done;
	struct qsee_listener *listener;
	u64 ticket;
	u32 id;
	bool receiving;
	bool stopped;
};

struct qcom_h130_qsee_user_listener *
qcom_h130_qsee_user_listener_open(struct device *dev,
				 struct qsee_listener_queue *queue,
				 struct qcom_h130_qsee_listener_scm *scm)
{
	struct qcom_h130_qsee_user_listener *file;

	if (!dev || IS_ERR_OR_NULL(queue) || IS_ERR_OR_NULL(scm))
		return ERR_PTR(-ENODEV);

	file = kzalloc(sizeof(*file), GFP_KERNEL);
	if (!file)
		return ERR_PTR(-ENOMEM);

	file->dev = get_device(dev);
	file->queue = queue;
	file->scm = scm;
	mutex_init(&file->lock);
	init_completion(&file->receiver_done);
	return file;
}

bool qcom_h130_qsee_user_listener_active(struct qcom_h130_qsee_user_listener *file)
{
	bool active;

	mutex_lock(&file->lock);
	active = file->listener != NULL;
	mutex_unlock(&file->lock);

	return active;
}

static void h130_qsee_listener_stop(struct qcom_h130_qsee_user_listener *file)
{
	file->stopped = true;
	qsee_listener_stop(file->listener);
}

static int h130_qsee_listener_release(struct qcom_h130_qsee_user_listener *file)
{
	int ret;

	ret = qsee_listener_release(file->listener);
	if (!ret) {
		file->listener = NULL;
		file->id = 0;
		file->stopped = false;
	}

	return ret;
}

static bool h130_qsee_listener_allowed(u32 id, u32 len)
{
	/* Exact unrounded registrations of the S6 qseecomd workers. Secure
	 * UI is not a plain-reply service and is deliberately absent here.
	 */
	switch (id) {
	case 0x2000: /* RPMB */
	case 0xc000: /* OPS */
		return len == 0x6400;
	case 0x3000: /* SSD */
	case 0x000a: /* filesystem */
	case 0x000b: /* time */
	case 0x1100: /* GP request cancellation */
		return len == 0x5000;
	case 0x7000: /* GP filesystem */
		return len == 0x7e000;
	case 0x9000: /* QISL */
		return len == 0x1f4;
	default:
		return false;
	}
}

static int h130_qsee_listener_register(struct qcom_h130_qsee_user_listener *file,
				      void __user *arg)
{
	struct h130_qsee_listener_registration request;
	struct qcom_h130_qsee_shared_pin pin = {};
	struct qcom_scm_qseecom_resp response;
	struct qsee_listener *listener;
	size_t extent;
	dma_addr_t checked_dma;
	int ret;

	if (copy_from_user(&request, arg, sizeof(request)))
		return -EFAULT;
	if (!h130_qsee_listener_allowed(request.id, request.len)) {
		dev_info_ratelimited(file->dev, "H130_QSEE_LISTENER unsupported id=%#x len=%u\n",
				     request.id, request.len);
		return -EOPNOTSUPP;
	}
	extent = PAGE_ALIGN((size_t)request.len);

	mutex_lock(&file->lock);
	if (file->listener) {
		ret = -EBUSY;
		goto unlock;
	}

	ret = qcom_h130_qsee_shared_pin_fd(file->dev, request.fd, extent, &pin);
	if (ret)
		goto unlock;
	if (pin.extent != extent) {
		ret = -EINVAL;
		goto unpin;
	}
	ret = qcom_h130_qsee_check_user_mapping(&pin, request.user_base, extent);
	if (ret)
		goto unpin;
	ret = qcom_h130_qsee_shared_pin_span(&pin, file->dev, extent, &checked_dma);
	if (ret)
		goto unpin;

	ret = qsee_listener_scm_lock(file->queue);
	if (ret)
		goto unpin;

	listener = qsee_listener_reserve(file->queue, request.id, pin.dmabuf);
	if (IS_ERR(listener)) {
		ret = PTR_ERR(listener);
		if (ret == -EEXIST)
			ret = -EBUSY;
		goto unlock_scm;
	}
	file->listener = listener;
	file->id = request.id;

	ret = qcom_scm_h130_listener_register(file->scm, file->id, pin.buf, extent,
					     &response);
	if (ret)
		goto retain;
	switch (response.result) {
	case QSEECOM_RESULT_SUCCESS:
		ret = qsee_listener_confirm(listener);
		if (ret)
			goto retain;
		break;
	case QSEECOM_RESULT_FAILURE:
	case U64_MAX:
		ret = h130_qsee_listener_release(file);
		if (ret)
			goto retain;
		ret = -EPERM;
		break;
	default:
		ret = -EPROTO;
		goto retain;
	}
	goto unlock_scm;

retain:
	/* The queue pin outlives the file when firmware ownership is uncertain. */
	h130_qsee_listener_stop(file);
	qsee_listener_scm_poison(file->queue);
unlock_scm:
	qsee_listener_scm_unlock(file->queue);
unpin:
	qcom_h130_qsee_shared_unpin(&pin);
unlock:
	mutex_unlock(&file->lock);
	dev_info(file->dev, "H130_QSEE_LISTENER id=%#x register=%d\n", request.id, ret);
	return ret;
}

static int h130_qsee_listener_receive(struct qcom_h130_qsee_user_listener *file)
{
	struct qsee_listener *listener;
	u64 ticket;
	int ret;

	mutex_lock(&file->lock);
	listener = file->listener;
	if (!listener || file->stopped) {
		mutex_unlock(&file->lock);
		return listener ? -ENODEV : -EINVAL;
	}
	if (file->receiving || file->ticket) {
		mutex_unlock(&file->lock);
		return -EBUSY;
	}

	reinit_completion(&file->receiver_done);
	file->receiving = true;
	mutex_unlock(&file->lock);

	/* Bound each internal wait and retain the OEM interruptible idle wait. */
	do {
		ret = qsee_listener_wait_request(listener, HZ, &ticket);
	} while (ret == -ETIMEDOUT);

	mutex_lock(&file->lock);
	if (file->stopped) {
		/* No request was handed to userspace in this race. */
		if (!ret)
			qsee_listener_complete(listener, ticket, -ECANCELED);
		ret = -ENODEV;
	} else if (!ret) {
		file->ticket = ticket;
	}
	file->receiving = false;
	complete_all(&file->receiver_done);
	mutex_unlock(&file->lock);

	return ret;
}

static int h130_qsee_listener_reply(struct qcom_h130_qsee_user_listener *file)
{
	int ret;

	mutex_lock(&file->lock);
	if (!file->listener || !file->ticket) {
		ret = -EINVAL;
	} else {
		ret = qsee_listener_complete(file->listener, file->ticket, 0);
		file->ticket = 0;
	}
	mutex_unlock(&file->lock);

	return ret;
}

static int h130_qsee_listener_unregister(struct qcom_h130_qsee_user_listener *file,
					bool closing)
{
	struct qcom_scm_qseecom_resp response;
	int ret;

	mutex_lock(&file->lock);
	if (!file->listener || file->stopped) {
		ret = file->stopped ? -ESHUTDOWN : -EINVAL;
		goto unlock;
	}

	/*
	 * A delivered request belongs to the userspace worker until REPLY.
	 * Last close cannot certify that an inherited VMA has stopped using it.
	 */
	if (file->ticket) {
		if (closing)
			h130_qsee_listener_stop(file);
		ret = -EBUSY;
		goto unlock;
	}

	h130_qsee_listener_stop(file);
	if (file->receiving) {
		mutex_unlock(&file->lock);
		wait_for_completion(&file->receiver_done);
		mutex_lock(&file->lock);
	}

	/* Stop and drain the receiver before waiting on any app transaction. */
	ret = qsee_listener_scm_lock(file->queue);
	if (ret)
		goto unlock;
	ret = qcom_scm_h130_listener_deregister(file->scm, file->id, &response);
	if (ret || response.result != QSEECOM_RESULT_SUCCESS) {
		/* Firmware may still use the queue-owned buffer reference. */
		qsee_listener_scm_poison(file->queue);
		ret = ret ?: -EPROTO;
	} else {
		ret = h130_qsee_listener_release(file);
	}
	qsee_listener_scm_unlock(file->queue);
unlock:
	mutex_unlock(&file->lock);
	return ret;
}

long qcom_h130_qsee_user_listener_ioctl(struct qcom_h130_qsee_user_listener *file,
				      unsigned int request, void __user *arg)
{
	switch (request) {
	case H130_QSEE_REGISTER_LISTENER:
		return h130_qsee_listener_register(file, arg);
	case H130_QSEE_UNREGISTER_LISTENER:
		return h130_qsee_listener_unregister(file, false);
	case H130_QSEE_RECEIVE_LISTENER:
		return h130_qsee_listener_receive(file);
	case H130_QSEE_REPLY_LISTENER:
		return h130_qsee_listener_reply(file);
	default:
		return -ENOTTY;
	}
}

void qcom_h130_qsee_user_listener_close(struct qcom_h130_qsee_user_listener *file)
{
	int ret;

	if (qcom_h130_qsee_user_listener_active(file)) {
		ret = h130_qsee_listener_unregister(file, true);
		if (ret)
			dev_warn(file->dev, "retaining H130 listener %u after close: %d\n",
				 file->id, ret);
	}
	put_device(file->dev);
	mutex_destroy(&file->lock);
	kfree(file);
}
