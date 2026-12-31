// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "qcom_h130_qsee_shared.h"

#define H130_ION_HEAP_ID	27
#define H130_ION_HEAP_TYPE_DMA	4

/* The OEM direct-fd ION ABI has the same layout for native and compat tasks. */
struct h130_ion_allocation {
	__u64 len;
	__u32 mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};

struct h130_ion_heap_data {
	char name[32];
	__u32 type;
	__u32 heap_id;
	__u32 reserved[3];
};

struct h130_ion_heap_query {
	__u32 count;
	__u32 reserved0;
	__u64 heaps;
	__u32 reserved1;
	__u32 reserved2;
};

#define H130_ION_ALLOC		_IOWR('I', 0, struct h130_ion_allocation)
#define H130_ION_HEAP_QUERY	_IOWR('I', 8, struct h130_ion_heap_query)

static_assert(H130_ION_ALLOC == 0xc0184900);
static_assert(H130_ION_HEAP_QUERY == 0xc0184908);
static_assert(sizeof(struct h130_ion_heap_data) == 52);

struct h130_ion {
	struct miscdevice misc;
	struct qcom_h130_qsee_shared_pool *pool;
};

static int h130_ion_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct h130_ion *ion = container_of(misc, struct h130_ion, misc);

	qcom_h130_qsee_shared_get(ion->pool);
	file->private_data = ion->pool;
	return nonseekable_open(inode, file);
}

static int h130_ion_release(struct inode *inode, struct file *file)
{
	qcom_h130_qsee_shared_put(file->private_data);
	return 0;
}

static long h130_ion_allocate(struct qcom_h130_qsee_shared_pool *pool, void __user *arg)
{
	struct h130_ion_allocation request;
	struct dma_buf *buffer;
	int fd, ret;

	if (copy_from_user(&request, arg, sizeof(request)))
		return -EFAULT;
	if (request.mask != BIT(H130_ION_HEAP_ID) || request.flags || request.unused)
		return -EINVAL;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	buffer = qcom_h130_qsee_shared_export(pool, request.len);
	if (IS_ERR(buffer)) {
		ret = PTR_ERR(buffer);
		goto put_fd;
	}

	/* An invalid user result buffer must not leave an installed descriptor. */
	request.fd = fd;
	if (copy_to_user(arg, &request, sizeof(request))) {
		ret = -EFAULT;
		dma_buf_put(buffer);
		goto put_fd;
	}
	fd_install(fd, buffer->file);
	return 0;

put_fd:
	put_unused_fd(fd);
	return ret;
}

static long h130_ion_query(void __user *arg)
{
	static const struct h130_ion_heap_data heap = {
		.name = "qsecom",
		.type = H130_ION_HEAP_TYPE_DMA,
		.heap_id = H130_ION_HEAP_ID,
	};
	struct h130_ion_heap_query query;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;
	if (query.reserved0 || query.reserved1 || query.reserved2)
		return -EINVAL;
	if (query.heaps) {
		if (!query.count)
			return -EINVAL;
		if (copy_to_user(u64_to_user_ptr(query.heaps), &heap, sizeof(heap)))
			return -EFAULT;
	}
	query.count = 1;
	return copy_to_user(arg, &query, sizeof(query)) ? -EFAULT : 0;
}

static long h130_ion_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
	void __user *data = (void __user *)arg;

	switch (command) {
	case H130_ION_ALLOC:
		return h130_ion_allocate(file->private_data, data);
	case H130_ION_HEAP_QUERY:
		return h130_ion_query(data);
	default:
		/* The VNDK v30 library probes a legacy handle ioctl before alloc. */
		return -ENOTTY;
	}
}

static const struct file_operations h130_ion_fops = {
	.owner = THIS_MODULE,
	.open = h130_ion_open,
	.release = h130_ion_release,
	.unlocked_ioctl = h130_ion_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static void h130_ion_unregister(void *data)
{
	struct h130_ion *ion = data;

	misc_deregister(&ion->misc);
	qcom_h130_qsee_shared_shutdown(ion->pool);
}

int qcom_h130_qsee_ion_register(struct device *dev)
{
	struct h130_ion *ion;
	int ret;

	ion = devm_kzalloc(dev, sizeof(*ion), GFP_KERNEL);
	if (!ion)
		return -ENOMEM;
	ion->pool = qcom_h130_qsee_shared_create(dev);
	if (IS_ERR(ion->pool))
		return PTR_ERR(ion->pool);

	ion->misc.minor = MISC_DYNAMIC_MINOR;
	ion->misc.name = "ion";
	ion->misc.fops = &h130_ion_fops;
	ion->misc.mode = 0600;
	ion->misc.parent = dev;
	ret = misc_register(&ion->misc);
	if (ret) {
		qcom_h130_qsee_shared_shutdown(ion->pool);
		return ret;
	}

	return devm_add_action_or_reset(dev, h130_ion_unregister, ion);
}

MODULE_IMPORT_NS("DMA_BUF");
