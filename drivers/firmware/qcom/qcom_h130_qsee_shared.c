// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/kref.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "qcom_h130_qsee_shared.h"

#define H130_QSEE_SHARED_BASE 0x9e400000
#define H130_QSEE_SHARED_SIZE (SZ_16M + SZ_4M)

struct qcom_h130_qsee_shared_pool {
	struct platform_device *allocator;
	struct device *scm_dev;
	struct mutex lock;
	struct kref ref;
	unsigned int active;
	bool stopped;
};

struct qcom_h130_qsee_shared_buf {
	struct qcom_h130_qsee_shared_pool *pool;
	void *cpu_addr;
	dma_addr_t dma_addr;
	size_t len;
	size_t size;
};

static DEFINE_MUTEX(h130_qsee_shared_owner_lock);
static bool h130_qsee_shared_owned;

static int h130_qsee_shared_attach(struct device *dev, struct device_node *scm)
{
	struct device_node *consumer, *node;
	const struct reserved_mem *region = NULL;
	int ret = -ENODEV;

	consumer = of_get_child_by_name(scm, "qsee-shared-memory");
	if (!consumer)
		return ret;

	if (!of_device_is_available(consumer) ||
	    of_count_phandle_with_args(consumer, "memory-region", NULL) != 1)
		goto put_consumer;

	node = of_parse_phandle(consumer, "memory-region", 0);
	if (!node)
		goto put_consumer;

	if (of_device_is_available(node) &&
	    of_device_is_compatible(node, "shared-dma-pool") &&
	    of_property_read_bool(node, "no-map") &&
	    !of_property_read_bool(node, "reusable") &&
	    !of_property_read_bool(node, "linux,dma-default") &&
	    !of_property_read_bool(node, "linux,cma-default"))
		region = of_reserved_mem_lookup(node);
	of_node_put(node);

	if (region && region->base == H130_QSEE_SHARED_BASE &&
	    region->size == H130_QSEE_SHARED_SIZE) {
		ret = of_reserved_mem_device_init_by_idx(dev, consumer, 0);
		if (!ret && !dev->dma_mem) {
			of_reserved_mem_device_release(dev);
			ret = -ENODEV;
		}
	}

put_consumer:
	of_node_put(consumer);
	return ret;
}

struct qcom_h130_qsee_shared_pool *
qcom_h130_qsee_shared_create(struct device *scm_dev)
{
	const dma_addr_t last = H130_QSEE_SHARED_BASE + H130_QSEE_SHARED_SIZE - 1;
	struct qcom_h130_qsee_shared_pool *pool;
	struct platform_device *allocator;
	int ret = -ENOMEM;

	if (!scm_dev || !of_machine_is_compatible("eebbk,h130") ||
	    !of_device_is_compatible(scm_dev->of_node, "qcom,scm-sm7150"))
		return ERR_PTR(-ENODEV);

	/* Firmware on this board uses the physical address of the pool. */
	if (device_iommu_mapped(scm_dev) || get_dma_ops(scm_dev) ||
	    scm_dev->dma_range_map || !scm_dev->dma_mask ||
	    *scm_dev->dma_mask < last ||
	    (scm_dev->bus_dma_limit && scm_dev->bus_dma_limit < last))
		return ERR_PTR(-EOPNOTSUPP);

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return ERR_PTR(-ENOMEM);

	allocator = platform_device_alloc("h130-qsee-shared", PLATFORM_DEVID_NONE);
	if (!allocator)
		goto free_pool;

	/* Use a private DMA context without registering a platform device. */
	allocator->dev.init_name = "h130-qsee-shared";
	allocator->dev.dma_mask = &allocator->dev.coherent_dma_mask;
	allocator->dev.coherent_dma_mask = DMA_BIT_MASK(32);

	mutex_lock(&h130_qsee_shared_owner_lock);
	if (h130_qsee_shared_owned) {
		ret = -EBUSY;
	} else {
		ret = h130_qsee_shared_attach(&allocator->dev, scm_dev->of_node);
		if (!ret)
			h130_qsee_shared_owned = true;
	}
	mutex_unlock(&h130_qsee_shared_owner_lock);
	if (ret)
		goto put_allocator;

	pool->allocator = allocator;
	pool->scm_dev = get_device(scm_dev);
	mutex_init(&pool->lock);
	kref_init(&pool->ref);
	return pool;

put_allocator:
	platform_device_put(allocator);
free_pool:
	kfree(pool);
	return ERR_PTR(ret);
}

static void h130_qsee_shared_release(struct kref *ref)
{
	struct qcom_h130_qsee_shared_pool *pool =
		container_of(ref, struct qcom_h130_qsee_shared_pool, ref);

	mutex_lock(&h130_qsee_shared_owner_lock);
	of_reserved_mem_device_release(&pool->allocator->dev);
	h130_qsee_shared_owned = false;
	mutex_unlock(&h130_qsee_shared_owner_lock);
	platform_device_put(pool->allocator);
	put_device(pool->scm_dev);
	mutex_destroy(&pool->lock);
	kfree(pool);
}

void qcom_h130_qsee_shared_get(struct qcom_h130_qsee_shared_pool *pool)
{
	kref_get(&pool->ref);
}

void qcom_h130_qsee_shared_put(struct qcom_h130_qsee_shared_pool *pool)
{
	kref_put(&pool->ref, h130_qsee_shared_release);
}

void qcom_h130_qsee_shared_shutdown(struct qcom_h130_qsee_shared_pool *pool)
{
	mutex_lock(&pool->lock);
	pool->stopped = true;
	mutex_unlock(&pool->lock);
	qcom_h130_qsee_shared_put(pool);
}

int qcom_h130_qsee_shared_destroy(struct qcom_h130_qsee_shared_pool *pool)
{
	mutex_lock(&pool->lock);
	if (pool->active) {
		mutex_unlock(&pool->lock);
		return -EBUSY;
	}
	pool->stopped = true;
	mutex_unlock(&pool->lock);
	qcom_h130_qsee_shared_put(pool);
	return 0;
}

static void h130_qsee_shared_scrub(struct device *dev, void *cpu_addr,
				  dma_addr_t dma_addr, size_t size)
{
	memzero_explicit(cpu_addr, size);
	/* Complete write-combined stores before returning these pages. */
	wmb();
	dma_free_wc(dev, size, cpu_addr, dma_addr);
}

struct qcom_h130_qsee_shared_buf *
qcom_h130_qsee_shared_alloc(struct qcom_h130_qsee_shared_pool *pool, size_t len,
			   void **cpu_addr, dma_addr_t *dma_addr)
{
	struct device *dev = &pool->allocator->dev;
	struct qcom_h130_qsee_shared_buf *buf;
	dma_addr_t addr;
	size_t size;
	void *vaddr;
	int ret = -ENOMEM;

	if (!len || !cpu_addr || !dma_addr)
		return ERR_PTR(-EINVAL);
	if (len > H130_QSEE_SHARED_SIZE)
		return ERR_PTR(-E2BIG);

	/* The coherent pool reserves power-of-two blocks, including padding. */
	size = PAGE_SIZE << get_order(len);
	if (size > H130_QSEE_SHARED_SIZE)
		return ERR_PTR(-E2BIG);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	mutex_lock(&pool->lock);
	if (pool->stopped) {
		ret = -ENODEV;
		goto unlock;
	}

	vaddr = dma_alloc_wc(dev, size, &addr, GFP_KERNEL);
	if (!vaddr)
		goto unlock;

	if (addr < H130_QSEE_SHARED_BASE ||
	    addr - H130_QSEE_SHARED_BASE > H130_QSEE_SHARED_SIZE - size ||
	    !IS_ALIGNED(addr - H130_QSEE_SHARED_BASE, size)) {
		h130_qsee_shared_scrub(dev, vaddr, addr, size);
		ret = -ERANGE;
		goto unlock;
	}

	/* Make zeroing by the coherent allocator visible before publication. */
	wmb();
	buf->pool = pool;
	buf->cpu_addr = vaddr;
	buf->dma_addr = addr;
	buf->len = len;
	buf->size = size;
	qcom_h130_qsee_shared_get(pool);
	pool->active++;
	mutex_unlock(&pool->lock);
	*cpu_addr = vaddr;
	*dma_addr = addr;
	return buf;

unlock:
	mutex_unlock(&pool->lock);
	kfree(buf);
	return ERR_PTR(ret);
}

int qcom_h130_qsee_shared_scm_span(const struct qcom_h130_qsee_shared_buf *buf,
				  const struct device *scm_dev, size_t len,
				  dma_addr_t *dma_addr)
{
	if (IS_ERR_OR_NULL(buf) || !scm_dev || buf->pool->scm_dev != scm_dev ||
	    !dma_addr || !len)
		return -EINVAL;
	if (len > buf->len)
		return -ERANGE;

	*dma_addr = buf->dma_addr;
	return 0;
}

void qcom_h130_qsee_shared_free(struct qcom_h130_qsee_shared_buf *buf)
{
	struct qcom_h130_qsee_shared_pool *pool;

	if (!buf)
		return;

	pool = buf->pool;
	mutex_lock(&pool->lock);
	h130_qsee_shared_scrub(&pool->allocator->dev, buf->cpu_addr, buf->dma_addr,
			      buf->size);
	pool->active--;
	mutex_unlock(&pool->lock);
	kfree(buf);
	qcom_h130_qsee_shared_put(pool);
}

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_H130_ION)
static int h130_qsee_dmabuf_attach(struct dma_buf *dmabuf,
				  struct dma_buf_attachment *attachment)
{
	/* The reserved physical range belongs to the H130 QSEE transport. */
	return -EOPNOTSUPP;
}

static struct sg_table *
h130_qsee_dmabuf_map(struct dma_buf_attachment *attachment,
		    enum dma_data_direction dir)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static void h130_qsee_dmabuf_unmap(struct dma_buf_attachment *attachment,
				 struct sg_table *table,
				 enum dma_data_direction dir)
{
}

static int h130_qsee_dmabuf_mmap(struct dma_buf *dmabuf,
			       struct vm_area_struct *vma)
{
	struct qcom_h130_qsee_shared_buf *buf = dmabuf->priv;
	unsigned long pages = dmabuf->size >> PAGE_SHIFT;

	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	if (vma->vm_pgoff >= pages || vma_pages(vma) > pages - vma->vm_pgoff)
		return -EINVAL;

	vm_flags_clear(vma, VM_MAYEXEC);
	return dma_mmap_wc(&buf->pool->allocator->dev, vma, buf->cpu_addr,
			   buf->dma_addr, dmabuf->size);
}

static int h130_qsee_dmabuf_sync(struct dma_buf *dmabuf,
			       enum dma_data_direction dir)
{
	/* Match ordering at the DMA-BUF CPU access boundary for WC mappings. */
	mb();
	return 0;
}

static void h130_qsee_dmabuf_release(struct dma_buf *dmabuf)
{
	qcom_h130_qsee_shared_free(dmabuf->priv);
}

static const struct dma_buf_ops h130_qsee_dmabuf_ops = {
	.attach = h130_qsee_dmabuf_attach,
	.map_dma_buf = h130_qsee_dmabuf_map,
	.unmap_dma_buf = h130_qsee_dmabuf_unmap,
	.mmap = h130_qsee_dmabuf_mmap,
	.begin_cpu_access = h130_qsee_dmabuf_sync,
	.end_cpu_access = h130_qsee_dmabuf_sync,
	.release = h130_qsee_dmabuf_release,
};

struct dma_buf *
qcom_h130_qsee_shared_export(struct qcom_h130_qsee_shared_pool *pool, u64 len)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct qcom_h130_qsee_shared_buf *buf;
	struct dma_buf *dmabuf;
	dma_addr_t addr;
	void *cpu;

	if (!len)
		return ERR_PTR(-EINVAL);
	if (len > H130_QSEE_SHARED_SIZE)
		return ERR_PTR(-E2BIG);

	/* Match ION's page-visible length, excluding power-of-two padding. */
	buf = qcom_h130_qsee_shared_alloc(pool, PAGE_ALIGN(len), &cpu, &addr);
	if (IS_ERR(buf))
		return ERR_CAST(buf);

	info.ops = &h130_qsee_dmabuf_ops;
	info.size = buf->len;
	info.flags = O_RDWR;
	info.priv = buf;
	info.exp_name = "h130-qsee";
	dmabuf = dma_buf_export(&info);
	if (IS_ERR(dmabuf))
		qcom_h130_qsee_shared_free(buf);

	return dmabuf;
}

int qcom_h130_qsee_shared_pin_span(const struct qcom_h130_qsee_shared_pin *pin,
				  const struct device *scm_dev, size_t len,
				  dma_addr_t *dma_addr)
{
	if (!pin || IS_ERR_OR_NULL(pin->dmabuf) ||
	    pin->dmabuf->ops != &h130_qsee_dmabuf_ops ||
	    pin->dmabuf->priv != pin->buf ||
	    pin->dmabuf->size != pin->extent)
		return -EINVAL;

	return qcom_h130_qsee_shared_scm_span(pin->buf, scm_dev, len, dma_addr);
}

int qcom_h130_qsee_shared_pin_fd(const struct device *scm_dev, int fd,
				size_t min_len, struct qcom_h130_qsee_shared_pin *pin)
{
	struct qcom_h130_qsee_shared_buf *buf;
	struct dma_buf *dmabuf;
	int ret;

	if (!scm_dev || !pin || !min_len)
		return -EINVAL;
	if (pin->dmabuf)
		return -EBUSY;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);
	if (dmabuf->ops != &h130_qsee_dmabuf_ops) {
		ret = -EOPNOTSUPP;
		goto put;
	}

	buf = dmabuf->priv;
	if (buf->pool->scm_dev != scm_dev) {
		ret = -EXDEV;
		goto put;
	}
	if (min_len > dmabuf->size || dmabuf->size != buf->len ||
	    buf->len > buf->size || !PAGE_ALIGNED(buf->len)) {
		ret = -ERANGE;
		goto put;
	}

	/* The fd reference keeps the allocation and its pool alive. */
	mutex_lock(&buf->pool->lock);
	if (buf->pool->stopped) {
		mutex_unlock(&buf->pool->lock);
		ret = -ESHUTDOWN;
		goto put;
	}
	*pin = (struct qcom_h130_qsee_shared_pin) {
		.dmabuf = dmabuf,
		.buf = buf,
		.extent = buf->len,
	};
	mutex_unlock(&buf->pool->lock);
	return 0;

put:
	dma_buf_put(dmabuf);
	return ret;
}

void qcom_h130_qsee_shared_unpin(struct qcom_h130_qsee_shared_pin *pin)
{
	struct dma_buf *dmabuf = pin->dmabuf;

	if (!dmabuf)
		return;

	*pin = (struct qcom_h130_qsee_shared_pin) {};
	dma_buf_put(dmabuf);
}

MODULE_IMPORT_NS("DMA_BUF");
#endif
