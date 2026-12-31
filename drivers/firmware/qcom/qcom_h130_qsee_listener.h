/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_LISTENER_H__
#define __QCOM_H130_QSEE_LISTENER_H__

#include <linux/types.h>

#include "qcom_h130_qsee_scm.h"

struct device;
struct dma_buf;
struct qsee_listener;
struct qsee_listener_queue;

struct qcom_scm_qseecom_resp;

enum qsee_listener_event_type {
	QSEE_LISTENER_EVENT_DONE,
	QSEE_LISTENER_EVENT_FIRMWARE_ERROR,
	QSEE_LISTENER_EVENT_REQUEST,
	QSEE_LISTENER_EVENT_BLOCKED,
};

struct qsee_listener_event {
	enum qsee_listener_event_type type;
	u32 listener_id;
	u32 session;
};

int qsee_listener_decode_response(int scm_status,
				  const struct qcom_scm_qseecom_resp *response,
				  struct qsee_listener_event *event);

/*
 * Use one queue per initialized H130 SCM endpoint. The transport is responsible
 * for secure authorization, DMA mapping and synchronization, and confirmation
 * that firmware no longer uses any buffer it releases. Drain and exclude new
 * callers before releasing handles or removing the DMA endpoint. All operations
 * are sleepable.
 */
struct qsee_listener_queue *qsee_listener_queue_create(struct device *dev);
int qsee_listener_queue_destroy(struct qsee_listener_queue *queue);

/*
 * Serialize all board transport SCM operations on this endpoint. Listener
 * WAIT/COMPLETE must run without the gate. Once poisoned, retain the queue,
 * SCM bindings, and any buffers whose firmware ownership is uncertain.
 */
int qsee_listener_scm_lock(struct qsee_listener_queue *queue);
void qsee_listener_scm_unlock(struct qsee_listener_queue *queue);
void qsee_listener_scm_poison(struct qsee_listener_queue *queue);

/*
 * Run one OEM Keymaster transaction for an authorized caller with a validated
 * app mapping. The caller holds the pin and contexts live throughout. This
 * function acquires the SCM gate itself. Zero denotes terminal success,
 * -EREMOTEIO terminal firmware failure, and -ESHUTDOWN a poisoned endpoint.
 * A handler or transport error is returned even if firmware later terminates.
 */
int qsee_listener_keymaster_transact(struct qsee_listener_queue *queue,
				    struct qcom_h130_qsee_listener_scm *scm,
				    struct qcom_h130_qsee_keymaster *app,
				    const struct qcom_h130_qsee_shared_pin *pin,
				    u32 window,
				    struct qcom_h130_qsee_app_range request,
				    struct qcom_h130_qsee_app_range response);

/*
 * Reserve an ID and pin its DMA buffer before attempting registration.
 * Confirm only after successful registration. Stop before draining callers.
 * Release only after failed registration or confirmed firmware unregistration.
 */
struct qsee_listener *
qsee_listener_reserve(struct qsee_listener_queue *queue, u32 id,
		      struct dma_buf *buf);
int qsee_listener_confirm(struct qsee_listener *listener);
void qsee_listener_stop(struct qsee_listener *listener);
int qsee_listener_release(struct qsee_listener *listener);

/*
 * Transport side: publish only after handing the buffer back to the CPU.
 * Take the reply once, then retire after firmware and the handler finish. After a
 * timeout or signal, the same ticket still needs to be retired.
 */
int qsee_listener_dispatch(struct qsee_listener_queue *queue, u32 id,
			   u64 *ticket);
int qsee_listener_wait_reply(struct qsee_listener_queue *queue, u64 ticket,
			     unsigned long timeout, int *status);
int qsee_listener_retire(struct qsee_listener_queue *queue, u64 ticket);

/*
 * Handler side: own the request after wait_request succeeds. Complete once,
 * after all accesses to the original DMA buffer have stopped, even if it may
 * have been cancelled. Status is zero or a negative errno. Wait timeouts on
 * both sides are finite durations in jiffies.
 */
int qsee_listener_wait_request(struct qsee_listener *listener,
			       unsigned long timeout, u64 *ticket);
int qsee_listener_complete(struct qsee_listener *listener, u64 ticket,
			   int status);

#endif /* __QCOM_H130_QSEE_LISTENER_H__ */
