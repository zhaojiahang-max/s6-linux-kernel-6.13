/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_USER_LISTENER_H__
#define __QCOM_H130_QSEE_USER_LISTENER_H__

#include <linux/ioctl.h>
#include <linux/types.h>

struct device;
struct qsee_listener_queue;
struct qcom_h130_qsee_listener_scm;
struct qcom_h130_qsee_user_listener;

/* Only the OEM native AArch64 listener ABI is supported here. */
struct h130_qsee_listener_registration {
	__u32 id;
	__s32 fd;
	__u64 user_base;
	__u32 len;
	__u32 padding;
};

#define H130_QSEE_REGISTER_LISTENER \
	_IOWR(0x97, 1, struct h130_qsee_listener_registration)
#define H130_QSEE_UNREGISTER_LISTENER	_IO(0x97, 2)
#define H130_QSEE_RECEIVE_LISTENER	_IO(0x97, 5)
#define H130_QSEE_REPLY_LISTENER		_IO(0x97, 6)

/*
 * The endpoint authorizes the caller and serializes the initial app/listener
 * role selection and registration. It must let RECEIVE run without holding
 * a file dispatch lock needed by another listener operation. The endpoint
 * owns the queue and SCM binding and must retain both if queue destruction
 * reports busy. Each open-file state holds its own SCM device reference.
 */
struct qcom_h130_qsee_user_listener *
qcom_h130_qsee_user_listener_open(struct device *dev,
				 struct qsee_listener_queue *queue,
				 struct qcom_h130_qsee_listener_scm *scm);
bool qcom_h130_qsee_user_listener_active(struct qcom_h130_qsee_user_listener *file);
long qcom_h130_qsee_user_listener_ioctl(struct qcom_h130_qsee_user_listener *file,
				      unsigned int request, void __user *arg);
void qcom_h130_qsee_user_listener_close(struct qcom_h130_qsee_user_listener *file);

#endif /* __QCOM_H130_QSEE_USER_LISTENER_H__ */
