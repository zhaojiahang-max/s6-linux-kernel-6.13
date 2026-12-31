// SPDX-License-Identifier: GPL-2.0-only

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/errno.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "qcom_h130_qsee_app.h"
#include "qcom_h130_qsee_listener.h"
#include "qcom_h130_qsee_user_listener.h"

/* Fixed-width forms of the original AArch64 userspace ABI. */
struct h130_qsee_app_query {
	__u8 name[64];
	__u32 app_id;
	__u32 app_arch;
};

struct h130_qsee_set_memory {
	__s32 fd;
	__u32 padding0;
	__u64 user_base;
	__u32 len;
	__u32 padding1;
};

#define H130_QSEE_VERSION	_IOWR(0x97, 10, __u32)
#define H130_QSEE_APP_QUERY	_IOWR(0x97, 15, struct h130_qsee_app_query)
#define H130_QSEE_SET_MEMORY	_IOWR(0x97, 8, struct h130_qsee_set_memory)
#define H130_QSEE_UNLOAD	_IO(0x97, 9)

static_assert(H130_QSEE_VERSION == 0xc004970a);
static_assert(H130_QSEE_APP_QUERY == 0xc048970f);
static_assert(H130_QSEE_SET_MEMORY == 0xc0189708);
static_assert(H130_QSEE_UNLOAD == 0x9709);

struct qcom_h130_qsee_app {
	struct device *dev;
	struct mutex lock;
	struct qcom_h130_qsee_shared_pin pin;
	unsigned long user_base;
	size_t len;
	u32 app_id;
};

struct qcom_h130_qsee_app *qcom_h130_qsee_app_open(struct device *dev)
{
	struct qcom_h130_qsee_app *app;

	if (!dev || !qcom_scm_is_available() ||
	    !of_machine_is_compatible("eebbk,h130") ||
	    !of_device_is_compatible(dev->of_node, "qcom,scm-sm7150"))
		return ERR_PTR(-ENODEV);

	app = kzalloc(sizeof(*app), GFP_KERNEL);
	if (!app)
		return ERR_PTR(-ENOMEM);

	app->dev = get_device(dev);
	mutex_init(&app->lock);
	return app;
}

static void h130_qsee_clear_binding(struct qcom_h130_qsee_app *app)
{
	qcom_h130_qsee_shared_unpin(&app->pin);
	app->user_base = 0;
	app->len = 0;
	app->app_id = 0;
}

void qcom_h130_qsee_app_close(struct qcom_h130_qsee_app *app)
{
	h130_qsee_clear_binding(app);
	put_device(app->dev);
	mutex_destroy(&app->lock);
	kfree(app);
}

int qcom_h130_qsee_check_user_mapping(const struct qcom_h130_qsee_shared_pin *pin,
				    unsigned long base, size_t len)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long end;
	int ret = -EINVAL;

	if (!mm || !pin->dmabuf || !IS_ALIGNED(base, PAGE_SIZE) || !len ||
	    len > pin->extent || check_add_overflow(base, len, &end) ||
	    !access_ok((void __user *)base, len))
		return -EINVAL;

	mmap_read_lock(mm);
	vma = vma_lookup(mm, base);
	if (vma && vma->vm_start == base && vma->vm_end >= end &&
	    vma->vm_file == pin->dmabuf->file && !vma->vm_pgoff &&
	    (vma->vm_flags & (VM_READ | VM_WRITE | VM_SHARED)) ==
	    (VM_READ | VM_WRITE | VM_SHARED))
		ret = 0;
	mmap_read_unlock(mm);

	return ret;
}

static long h130_qsee_query(struct qcom_h130_qsee_app *app, void __user *data)
{
	struct h130_qsee_app_query request;
	u32 id;
	int ret;

	if (app->app_id)
		return -EBUSY;
	if (copy_from_user(&request, data, sizeof(request)))
		return -EFAULT;
	if (strncmp(request.name, "keymaster64", sizeof(request.name)) &&
	    strncmp(request.name, "keymaster", sizeof(request.name)))
		return -ENOENT;

	ret = qcom_scm_qseecom_app_get_id(request.name, &id);
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	if (!id || strcmp(request.name, "keymaster64"))
		return -EOPNOTSUPP;

	request.app_id = id;
	/* The OEM leaves app_arch zero for a bootloader-preloaded entry. */
	request.app_arch = 0;
	if (copy_to_user(data, &request, sizeof(request)))
		return -EFAULT;
	app->app_id = id;
	return -EEXIST;
}

static long h130_qsee_bind_memory(struct qcom_h130_qsee_app *app, void __user *data)
{
	struct qcom_h130_qsee_shared_pin pin = {};
	struct h130_qsee_set_memory request;
	int ret;

	if (!app->app_id)
		return -EINVAL;
	if (app->pin.dmabuf)
		return -EBUSY;
	if (copy_from_user(&request, data, sizeof(request)))
		return -EFAULT;

	ret = qcom_h130_qsee_shared_pin_fd(app->dev, request.fd, request.len, &pin);
	if (ret)
		return ret;

	ret = qcom_h130_qsee_check_user_mapping(&pin, request.user_base, request.len);
	if (ret) {
		qcom_h130_qsee_shared_unpin(&pin);
		return ret;
	}

	app->pin = pin;
	app->user_base = request.user_base;
	app->len = request.len;
	return 0;
}

long qcom_h130_qsee_app_ioctl(struct qcom_h130_qsee_app *app,
			    unsigned int request, void __user *data)
{
	switch (request) {
	case H130_QSEE_VERSION:
		return put_user((u32)0x14, (u32 __user *)data) ? -EFAULT : 0;
	case H130_QSEE_APP_QUERY:
		return h130_qsee_query(app, data);
	case H130_QSEE_SET_MEMORY:
		return h130_qsee_bind_memory(app, data);
	case H130_QSEE_UNLOAD:
		h130_qsee_clear_binding(app);
		return 0;
	default:
		return -ENOTTY;
	}
}

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_H130_ANDROID)

struct h130_qsee_send_cmd {
	__u64 request;
	__u32 request_size;
	__u32 pad0;
	__u64 response;
	__u32 response_size;
	__u32 pad1;
};

#define H130_QSEE_SEND_CMD	_IOWR(0x97, 3, struct h130_qsee_send_cmd)
static_assert(H130_QSEE_SEND_CMD == 0xc0209703);

struct h130_qsee_android {
	struct miscdevice misc;
	struct qsee_listener_queue *queue;
	struct qcom_h130_qsee_listener_scm *scm;
	struct qcom_h130_qsee_keymaster *km;
	struct kref refs;
};

enum h130_client {
	H130_DISALLOWED,
	H130_LISTENER,
	H130_KEYMASTER,
	H130_GATEKEEPER,
};

struct h130_qsee_file {
	struct h130_qsee_android *endpoint;
	struct qcom_h130_qsee_user_listener *listener;
	struct qcom_h130_qsee_app *app;
	enum h130_client role;
};

static enum h130_client h130_qsee_role(void)
{
	enum h130_client role = H130_DISALLOWED;
	u32 secid = 0, len = 0;
	char *ctx = NULL;
	bool system = uid_eq(current_euid(), KUIDT_INIT(1000));

	if (!system && !uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return role;
	security_cred_getsecid(current_cred(), &secid);
	if (!secid || security_secid_to_secctx(secid, &ctx, &len) || !ctx)
		return role;
	if (len == sizeof("u:r:tee:s0") && !memcmp(ctx, "u:r:tee:s0", len) &&
	    capable(CAP_SYS_RAWIO))
		role = H130_LISTENER;
	if (system && len == sizeof("u:r:vendor_hal_keymaster_qti:s0") &&
	    !memcmp(ctx, "u:r:vendor_hal_keymaster_qti:s0", len))
		role = H130_KEYMASTER;
	/* Both stock HALs use libkeymasterdeviceutils and the same preloaded
	 * trustlet. Keep their file descriptors bound to the opening domain.
	 */
	if (system && len == sizeof("u:r:vendor_hal_gatekeeper_qti:s0") &&
	    !memcmp(ctx, "u:r:vendor_hal_gatekeeper_qti:s0", len))
		role = H130_GATEKEEPER;
	security_release_secctx(ctx, len);
	return role;
}

static int h130_qsee_send(struct h130_qsee_file *client, void __user *arg)
{
	struct h130_qsee_android *endpoint = client->endpoint;
	struct qcom_h130_qsee_app *app = client->app;
	struct qcom_h130_qsee_app_range request, response;
	struct h130_qsee_send_cmd cmd;
	int ret;

	if (!app->pin.dmabuf || !app->app_id ||
	    app->app_id != qcom_scm_h130_keymaster_app_id(endpoint->km))
		return -ENODEV;
	if (copy_from_user(&cmd, arg, sizeof(cmd)))
		return -EFAULT;
	if (cmd.request < app->user_base || cmd.response < app->user_base ||
	    cmd.request - app->user_base >= app->len ||
	    cmd.response - app->user_base >= app->len)
		return -EINVAL;
	request.offset = cmd.request - app->user_base;
	request.len = cmd.request_size;
	response.offset = cmd.response - app->user_base;
	response.len = cmd.response_size;
	ret = qcom_h130_qsee_check_user_mapping(&app->pin, app->user_base, app->len);
	if (ret)
		return ret;
	return qsee_listener_keymaster_transact(endpoint->queue, endpoint->scm,
						endpoint->km, &app->pin, app->len,
						request, response);
}

static void h130_endpoint_free(struct kref *ref)
{
	struct h130_qsee_android *endpoint = container_of(ref, struct h130_qsee_android, refs);

	/* A pending secure-world reference must survive ambiguous close. */
	if (qsee_listener_queue_destroy(endpoint->queue))
		return;
	if (qcom_scm_h130_keymaster_destroy(endpoint->km))
		return;
	qcom_scm_h130_listener_destroy(endpoint->scm);
	kfree(endpoint);
}

static int h130_android_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct h130_qsee_android *endpoint = container_of(misc, struct h130_qsee_android, misc);
	enum h130_client role = h130_qsee_role();
	struct h130_qsee_file *client;
	int ret = 0;

	if (role == H130_DISALLOWED) {
		dev_warn_ratelimited(misc->parent, "H130_QSEE denied comm=%s uid=%u\n",
				     current->comm, __kuid_val(current_euid()));
		return -EACCES;
	}
	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	client->endpoint = endpoint;
	client->role = role;
	if (role == H130_LISTENER) {
		client->listener = qcom_h130_qsee_user_listener_open(misc->parent,
								    endpoint->queue,
								    endpoint->scm);
		ret = PTR_ERR_OR_ZERO(client->listener);
	} else {
		client->app = qcom_h130_qsee_app_open(misc->parent);
		ret = PTR_ERR_OR_ZERO(client->app);
	}
	if (ret) {
		kfree(client);
		return ret;
	}
	kref_get(&endpoint->refs);
	file->private_data = client;
	dev_info_ratelimited(misc->parent, "H130_QSEE open role=%u\n", role);
	return nonseekable_open(inode, file);
}

static int h130_android_release(struct inode *inode, struct file *file)
{
	struct h130_qsee_file *client = file->private_data;

	if (client->listener)
		qcom_h130_qsee_user_listener_close(client->listener);
	if (client->app)
		qcom_h130_qsee_app_close(client->app);
	kref_put(&client->endpoint->refs, h130_endpoint_free);
	kfree(client);
	return 0;
}

static long h130_android_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct h130_qsee_file *client = file->private_data;
	struct h130_qsee_android *endpoint = client->endpoint;
	struct qcom_h130_qsee_app *app = client->app;
	void __user *data = (void __user *)arg;
	long ret;

	if (h130_qsee_role() != client->role)
		return -EACCES;
	if (cmd == H130_QSEE_VERSION)
		return put_user((u32)0x14, (u32 __user *)data) ? -EFAULT : 0;
	if (!app)
		return qcom_h130_qsee_user_listener_ioctl(client->listener, cmd, data);
	if (mutex_lock_interruptible(&app->lock))
		return -ERESTARTSYS;
	if (cmd == H130_QSEE_SEND_CMD) {
		ret = h130_qsee_send(client, data);
	} else if (cmd == H130_QSEE_APP_QUERY) {
		ret = qsee_listener_scm_lock(endpoint->queue);
		if (!ret) {
			ret = qcom_h130_qsee_app_ioctl(app, cmd, data);
			qsee_listener_scm_unlock(endpoint->queue);
		}
	} else {
		ret = qcom_h130_qsee_app_ioctl(app, cmd, data);
	}
	mutex_unlock(&app->lock);
	if (client->role == H130_GATEKEEPER)
		dev_info_ratelimited(app->dev, "H130_QSEE_GATEKEEPER ioctl=%#x ret=%ld\n", cmd, ret);
	else
		dev_info_ratelimited(app->dev, "H130_QSEE_KEYMASTER ioctl=%#x ret=%ld\n", cmd, ret);
	return ret;
}

static const struct file_operations h130_android_fops = {
	.owner = THIS_MODULE,
	.open = h130_android_open,
	.release = h130_android_release,
	.unlocked_ioctl = h130_android_ioctl,
};

static void h130_android_unregister(void *data)
{
	struct h130_qsee_android *endpoint = data;

	misc_deregister(&endpoint->misc);
	kref_put(&endpoint->refs, h130_endpoint_free);
}

int qcom_h130_qsee_android_register(struct device *dev)
{
	struct h130_qsee_android *endpoint;
	int ret;

	endpoint = kzalloc(sizeof(*endpoint), GFP_KERNEL);
	if (!endpoint)
		return -ENOMEM;
	kref_init(&endpoint->refs);
	endpoint->scm = qcom_scm_h130_listener_prepare(dev, QCOM_H130_QSEE_LISTENER_SMCINVOKE);
	if (IS_ERR(endpoint->scm)) {
		ret = PTR_ERR(endpoint->scm);
		goto free_endpoint;
	}
	endpoint->km = qcom_scm_h130_keymaster_prepare(endpoint->scm);
	if (IS_ERR(endpoint->km)) {
		ret = PTR_ERR(endpoint->km);
		goto free_scm;
	}
	endpoint->queue = qsee_listener_queue_create(dev);
	if (IS_ERR(endpoint->queue)) {
		ret = PTR_ERR(endpoint->queue);
		goto free_km;
	}

	endpoint->misc.minor = MISC_DYNAMIC_MINOR;
	endpoint->misc.name = "qseecom";
	endpoint->misc.mode = 0600;
	endpoint->misc.parent = dev;
	endpoint->misc.fops = &h130_android_fops;
	ret = misc_register(&endpoint->misc);
	if (ret) {
		kref_put(&endpoint->refs, h130_endpoint_free);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, h130_android_unregister, endpoint);
	if (!ret)
		dev_info(dev, "H130_QSEE_ANDROID transport ready\n");
	return ret;

free_km:
	qcom_scm_h130_keymaster_destroy(endpoint->km);
free_scm:
	qcom_scm_h130_listener_destroy(endpoint->scm);
free_endpoint:
	kfree(endpoint);
	return ret;
}

#endif

#if IS_ENABLED(CONFIG_QCOM_QSEECOM_H130_APP_DIAG)

static int h130_qsee_diag_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct qcom_h130_qsee_app *app;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	app = qcom_h130_qsee_app_open(misc->parent);
	if (IS_ERR(app))
		return PTR_ERR(app);

	file->private_data = app;
	return nonseekable_open(inode, file);
}

static int h130_qsee_diag_release(struct inode *inode, struct file *file)
{
	qcom_h130_qsee_app_close(file->private_data);
	return 0;
}

static long h130_qsee_diag_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qcom_h130_qsee_app *app = file->private_data;
	long ret;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	if (mutex_lock_interruptible(&app->lock))
		return -ERESTARTSYS;

	ret = qcom_h130_qsee_app_ioctl(app, cmd, (void __user *)arg);
	mutex_unlock(&app->lock);
	return ret;
}

static const struct file_operations h130_qsee_diag_fops = {
	.owner = THIS_MODULE,
	.open = h130_qsee_diag_open,
	.release = h130_qsee_diag_release,
	.unlocked_ioctl = h130_qsee_diag_ioctl,
};

static void h130_qsee_diag_unregister(void *data)
{
	misc_deregister(data);
}

int qcom_h130_qsee_app_diag_register(struct device *dev)
{
	struct miscdevice *misc;
	int ret;

	misc = devm_kzalloc(dev, sizeof(*misc), GFP_KERNEL);
	if (!misc)
		return -ENOMEM;
	misc->minor = MISC_DYNAMIC_MINOR;
	misc->name = "qseecom";
	misc->mode = 0600;
	misc->parent = dev;
	misc->fops = &h130_qsee_diag_fops;

	ret = misc_register(misc);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, h130_qsee_diag_unregister, misc);
	if (!ret)
		dev_info(dev, "H130_QSEE_APP_DIAG lookup and binding ready\n");
	return ret;
}

#endif
