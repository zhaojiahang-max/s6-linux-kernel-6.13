/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_SCM_H__
#define __QCOM_H130_QSEE_SCM_H__

#include <linux/types.h>

struct device;
struct qcom_h130_qsee_shared_buf;
struct qcom_h130_qsee_listener_scm;
struct qcom_scm_qseecom_resp;

enum qcom_h130_qsee_listener_abi {
	QCOM_H130_QSEE_LISTENER_LEGACY,
	QCOM_H130_QSEE_LISTENER_SMCINVOKE,
};

/*
 * Prepare before starting any listeners or application transactions. The
 * trusted transport selects its established registration ABI explicitly.
 * The binding never retries a rejected or indeterminate call with another ABI.
 */
struct qcom_h130_qsee_listener_scm *
qcom_scm_h130_listener_prepare(struct device *scm_dev,
			      enum qcom_h130_qsee_listener_abi abi);

/*
 * Drain users and obtain confirmed firmware quiescence before release. In
 * particular, retain any mapped listener allocation and the SCM binding when a
 * call returns an error and firmware ownership cannot be determined.
 */
void qcom_scm_h130_listener_destroy(struct qcom_h130_qsee_listener_scm *scm);

/*
 * The board transport owns registration, DMA synchronization and the request
 * queue. Call only for a reserved listener and its pinned shared allocation,
 * and keep the allocation pinned until deregistration is confirmed and all
 * accesses have stopped. Zero denotes an SCM reply, not QSEECOM success.
 */
int qcom_scm_h130_listener_register(struct qcom_h130_qsee_listener_scm *scm,
				   u32 id,
				   const struct qcom_h130_qsee_shared_buf *buf,
				   size_t len, struct qcom_scm_qseecom_resp *resp);
int qcom_scm_h130_listener_deregister(struct qcom_h130_qsee_listener_scm *scm,
				     u32 id, struct qcom_scm_qseecom_resp *resp);

/*
 * Respond only after the registered listener releases the pending ticket.
 * This binding supports replies without auxiliary DMA mappings. The whitelist
 * metadata remains in private TZ memory for the lifetime of the SCM binding.
 */
int qcom_scm_h130_listener_reply_empty(struct qcom_h130_qsee_listener_scm *scm,
				      u32 id, bool success,
				      struct qcom_scm_qseecom_resp *resp);

/*
 * Continue the same app transaction after the matching listener is available.
 * @blocked is the preceding firmware reply, and @app_id is the authorized app
 * ID for that transaction. The SMCInvoke ABI uses the returned session value.
 */
int qcom_scm_h130_listener_continue(struct qcom_h130_qsee_listener_scm *scm,
				   u32 listener_id, u32 app_id,
				   const struct qcom_scm_qseecom_resp *blocked,
				   struct qcom_scm_qseecom_resp *resp);

struct qcom_h130_qsee_keymaster;
struct qcom_h130_qsee_shared_pin;

struct qcom_h130_qsee_app_range {
	u32 offset;
	u32 len;
};

/*
 * Bind the preloaded OEM keymaster64 only, using the already validated
 * H130 listener endpoint. The transport authorizes access and serializes
 * each complete transaction, including listener replies and continuation.
 */
struct qcom_h130_qsee_keymaster *
qcom_scm_h130_keymaster_prepare(struct qcom_h130_qsee_listener_scm *listener);
u32 qcom_scm_h130_keymaster_app_id(const struct qcom_h130_qsee_keymaster *app);
bool qcom_scm_h130_keymaster_matches(const struct qcom_h130_qsee_keymaster *app,
				    const struct qcom_h130_qsee_listener_scm *listener,
				    const struct device *dev);
bool qcom_scm_h130_keymaster_pending(struct qcom_h130_qsee_keymaster *app);

/*
 * The caller holds the imported pin through entry, and supplies the original
 * validated SET_MEM_PARAM window. The binding keeps a separate DMA-BUF
 * reference until a terminal reply. Zero returns a firmware reply.
 */
int qcom_scm_h130_keymaster_send(struct qcom_h130_qsee_keymaster *app,
				const struct qcom_h130_qsee_shared_pin *pin,
				u32 window, struct qcom_h130_qsee_app_range request,
				struct qcom_h130_qsee_app_range response,
				struct qcom_scm_qseecom_resp *result);

/*
 * Only call finish with the terminal response from the same serialized
 * transaction after processing its listeners. Retain the binding and buffer
 * if the transport cannot establish quiescence. Drain callers before destroy.
 */
int qcom_scm_h130_keymaster_finish(struct qcom_h130_qsee_keymaster *app,
				  const struct qcom_scm_qseecom_resp *result);
int qcom_scm_h130_keymaster_destroy(struct qcom_h130_qsee_keymaster *app);

#endif /* __QCOM_H130_QSEE_SCM_H__ */
