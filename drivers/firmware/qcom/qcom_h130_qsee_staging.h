/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_STAGING_H__
#define __QCOM_H130_QSEE_STAGING_H__

#include <linux/types.h>

struct device;
struct qcom_h130_qsee_staging;

struct qcom_h130_qsee_staging *
qcom_h130_qsee_staging_alloc(struct device *dev, const void *image, size_t len,
			    dma_addr_t *dma_addr);
void qcom_h130_qsee_staging_free(struct qcom_h130_qsee_staging *staging);

#endif /* __QCOM_H130_QSEE_STAGING_H__ */
