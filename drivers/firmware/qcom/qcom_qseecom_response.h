/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_QSEECOM_RESPONSE_H__
#define __QCOM_QSEECOM_RESPONSE_H__

#include <linux/types.h>

/**
 * struct qcom_scm_qseecom_resp - QSEECOM SCM call response.
 * @result:    Result or status of the SCM call. See &enum qcom_scm_qseecom_result.
 * @resp_type: Result-specific response type or continuation value.
 * @data:      Result-specific response data.
 */
struct qcom_scm_qseecom_resp {
	u64 result;
	u64 resp_type;
	u64 data;
};

enum qcom_scm_qseecom_result {
	QSEECOM_RESULT_SUCCESS			= 0,
	QSEECOM_RESULT_INCOMPLETE		= 1,
	QSEECOM_RESULT_BLOCKED_ON_LISTENER	= 2,
	QSEECOM_RESULT_FAILURE			= 0xFFFFFFFF,
};

#endif /* __QCOM_QSEECOM_RESPONSE_H__ */
