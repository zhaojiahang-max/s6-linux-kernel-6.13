/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_SCM_DESC_H__
#define __QCOM_H130_QSEE_SCM_DESC_H__

#include <linux/errno.h>
#include <linux/limits.h>

#include "qcom_h130_qsee_scm.h"
#include "qcom_qseecom_response.h"
#include "qcom_scm.h"

#define H130_QSEE_OS_OWNER		50
#define H130_QSEE_LISTENER_SERVICE	2
#define H130_QSEE_LISTENER_TABLE_SIZE	32

static inline struct qcom_scm_desc
h130_qsee_register_desc(enum qcom_h130_qsee_listener_abi abi, u32 id,
			dma_addr_t dma_addr, u32 len)
{
	return (struct qcom_scm_desc) {
		.owner = H130_QSEE_OS_OWNER,
		.svc = H130_QSEE_LISTENER_SERVICE,
		.cmd = abi == QCOM_H130_QSEE_LISTENER_SMCINVOKE ? 0x06 : 0x01,
		.arginfo = QCOM_SCM_ARGS(3, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL),
		.args = { id, dma_addr, len },
	};
}

static inline struct qcom_scm_desc h130_qsee_deregister_desc(u32 id)
{
	return (struct qcom_scm_desc) {
		.owner = H130_QSEE_OS_OWNER,
		.svc = H130_QSEE_LISTENER_SERVICE,
		.cmd = 0x02,
		.arginfo = QCOM_SCM_ARGS(1, QCOM_SCM_VAL),
		.args = { id },
	};
}

static inline struct qcom_scm_desc
h130_qsee_reply_desc(u32 id, bool success, phys_addr_t empty_table)
{
	return (struct qcom_scm_desc) {
		.owner = H130_QSEE_OS_OWNER,
		.svc = H130_QSEE_LISTENER_SERVICE,
		.cmd = 0x05,
		.arginfo = QCOM_SCM_ARGS(4, QCOM_SCM_VAL, QCOM_SCM_VAL,
					 QCOM_SCM_RW, QCOM_SCM_VAL),
		.args = { id, success ? QSEECOM_RESULT_SUCCESS : QSEECOM_RESULT_FAILURE,
			  empty_table, H130_QSEE_LISTENER_TABLE_SIZE },
	};
}

static inline int
h130_qsee_continue_desc(enum qcom_h130_qsee_listener_abi abi, u32 listener_id,
			u32 app_id, const struct qcom_scm_qseecom_resp *blocked,
			struct qcom_scm_desc *desc)
{
	if (!blocked || !desc)
		return -EINVAL;
	if (blocked->result != QSEECOM_RESULT_BLOCKED_ON_LISTENER ||
	    blocked->data != listener_id || blocked->resp_type > U32_MAX)
		return -EPROTO;

	*desc = (struct qcom_scm_desc) {
		.owner = H130_QSEE_OS_OWNER,
		.svc = H130_QSEE_LISTENER_SERVICE,
		.cmd = abi == QCOM_H130_QSEE_LISTENER_SMCINVOKE ? 0x07 : 0x04,
		.arginfo = QCOM_SCM_ARGS(1, QCOM_SCM_VAL),
		.args = { abi == QCOM_H130_QSEE_LISTENER_SMCINVOKE ?
			  blocked->resp_type : app_id },
	};
	return 0;
}

static inline int h130_qsee_keymaster_desc(u32 app_id, dma_addr_t base,
					   u32 window,
					   struct qcom_h130_qsee_app_range request,
					   struct qcom_h130_qsee_app_range response,
					   phys_addr_t table, struct qcom_scm_desc *desc)
{
	dma_addr_t req_addr, rsp_addr;

	/* Match the OEM window rules, including an in-window zero-length response. */
	if (!desc || !table || !request.len)
		return -EINVAL;
	if (request.offset >= window || response.offset >= window ||
	    request.len > window - request.offset ||
	    response.len > window - response.offset ||
	    response.len > window - request.len)
		return -ERANGE;
	if (base > (dma_addr_t)~0 - (window - 1))
		return -EOVERFLOW;

	req_addr = base + request.offset;
	rsp_addr = base + response.offset;
	*desc = (struct qcom_scm_desc) {
		.owner = 48,
		.svc = 0,
		.cmd = 0x06,
		.arginfo = QCOM_SCM_ARGS(7, QCOM_SCM_VAL, QCOM_SCM_RW,
					 QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL,
					 QCOM_SCM_RW, QCOM_SCM_VAL),
		.args = { app_id, req_addr, request.len, rsp_addr, response.len,
			  table, H130_QSEE_LISTENER_TABLE_SIZE },
	};
	return 0;
}

#endif /* __QCOM_H130_QSEE_SCM_DESC_H__ */
