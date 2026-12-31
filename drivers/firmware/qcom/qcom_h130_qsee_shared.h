/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_H130_QSEE_SHARED_H__
#define __QCOM_H130_QSEE_SHARED_H__

#include <linux/types.h>

struct device;
struct dma_buf;
struct qcom_h130_qsee_shared_pool;
struct qcom_h130_qsee_shared_buf;

/*
 * The transport must keep the SCM endpoint initialized and serialize pool
 * destruction against new callers. Destroy returns -EBUSY with live buffers.
 */
struct qcom_h130_qsee_shared_pool *
qcom_h130_qsee_shared_create(struct device *scm_dev);
int qcom_h130_qsee_shared_destroy(struct qcom_h130_qsee_shared_pool *pool);

/*
 * The caller owns all accesses and DMA ordering for the returned buffer.
 * Use the CPU pointer only while CPU-owned and complete all firmware and
 * handler accesses before freeing the buffer. All operations can sleep.
 */
struct qcom_h130_qsee_shared_buf *
qcom_h130_qsee_shared_alloc(struct qcom_h130_qsee_shared_pool *pool, size_t len,
			   void **cpu_addr, dma_addr_t *dma_addr);
/* The caller must pin the allocation throughout every use of the span. */
int qcom_h130_qsee_shared_scm_span(const struct qcom_h130_qsee_shared_buf *buf,
				  const struct device *scm_dev, size_t len,
				  dma_addr_t *dma_addr);
void qcom_h130_qsee_shared_free(struct qcom_h130_qsee_shared_buf *buf);

/*
 * Keep a pool reference while an allocation caller is live. Shutdown rejects
 * further allocations and drops the owner reference; existing buffers and
 * mappings remain valid until their last reference is released.
 */
void qcom_h130_qsee_shared_get(struct qcom_h130_qsee_shared_pool *pool);
void qcom_h130_qsee_shared_put(struct qcom_h130_qsee_shared_pool *pool);
void qcom_h130_qsee_shared_shutdown(struct qcom_h130_qsee_shared_pool *pool);
struct dma_buf *
qcom_h130_qsee_shared_export(struct qcom_h130_qsee_shared_pool *pool, u64 len);

/*
 * Import one heap-27 DMA-BUF from the calling task for the exact SCM device.
 * The caller serializes access to a zero-initialized pin and releases it once
 * firmware and handler accesses have ended. The pin owns one DMA-BUF reference;
 * the buffer and extent are borrowed from that reference. A failed import does
 * not change the pin. The caller separately limits app I/O to the validated
 * SET_MEM_PARAM length, which can be smaller than the page-aligned extent.
 */
struct qcom_h130_qsee_shared_pin {
	struct dma_buf *dmabuf;
	const struct qcom_h130_qsee_shared_buf *buf;
	size_t extent;
};

int qcom_h130_qsee_shared_pin_fd(const struct device *scm_dev, int fd,
				size_t min_len, struct qcom_h130_qsee_shared_pin *pin);
/* The caller pins and serializes the handle for the duration of this check. */
int qcom_h130_qsee_shared_pin_span(const struct qcom_h130_qsee_shared_pin *pin,
				  const struct device *scm_dev, size_t len,
				  dma_addr_t *dma_addr);
void qcom_h130_qsee_shared_unpin(struct qcom_h130_qsee_shared_pin *pin);

int qcom_h130_qsee_ion_register(struct device *dev);

#endif /* __QCOM_H130_QSEE_SHARED_H__ */
