/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_APP_H__
#define __QCOM_H130_QSEE_APP_H__

#include <linux/types.h>

#include "qcom_h130_qsee_shared.h"

struct device;
struct qcom_h130_qsee_app;

/*
 * Give each authorized native OEM client one file-handle state. Serialize
 * operations and keep a bound buffer pinned until all firmware/handler
 * references have quiesced. No operation here unloads the factory trustlet.
 */
struct qcom_h130_qsee_app *qcom_h130_qsee_app_open(struct device *dev);
void qcom_h130_qsee_app_close(struct qcom_h130_qsee_app *app);
long qcom_h130_qsee_app_ioctl(struct qcom_h130_qsee_app *app,
			    unsigned int request, void __user *data);

int qcom_h130_qsee_app_diag_register(struct device *dev);
int qcom_h130_qsee_android_register(struct device *dev);

/* Validate that the numeric offset-zero pointer refers to the pinned buffer. */
int qcom_h130_qsee_check_user_mapping(const struct qcom_h130_qsee_shared_pin *pin,
				    unsigned long base, size_t len);

#endif
