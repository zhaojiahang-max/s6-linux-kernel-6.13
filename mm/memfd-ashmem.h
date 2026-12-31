/* SPDX-License-Identifier: GPL-2.0-only */
/* Android 16 libcutils memfd compatibility; included only by mm/shmem.c. */
#include <linux/memfd.h>
#include <linux/compat.h>

#define ASHMEM_GET_NAME		_IOR(0x77, 2, char[256])
#define ASHMEM_GET_SIZE		_IO(0x77, 4)
#define ASHMEM_SET_PROT_MASK	_IOW(0x77, 5, unsigned long)
#define ASHMEM_GET_PROT_MASK	_IO(0x77, 6)
#define ASHMEM_PIN		_IOW(0x77, 7, __u32[2])
#define ASHMEM_UNPIN		_IOW(0x77, 8, __u32[2])
#define ASHMEM_GET_PIN_STATUS	_IO(0x77, 9)
#define ASHMEM_PURGE_ALL_CACHES	_IO(0x77, 10)
#define ASHMEM_GET_FILE_ID	_IOR(0x77, 11, unsigned long)

static long shmem_ashmem_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	const char *name;
	bool writable;
	long seals;

	/* Only the internal mount has immutable pseudo-dentry names. */
	if (file->f_path.mnt != shm_mnt || _IOC_TYPE(cmd) != 0x77)
		return -ENOTTY;
	name = (const char *)file_dentry(file)->d_name.name;
	if (strncmp(name, "memfd:", 6))
		return -ENOTTY;

	switch (cmd) {
	case ASHMEM_GET_NAME: {
		char buf[256] = {};

		strscpy(buf, name + 6, sizeof(buf));
		return copy_to_user((void __user *)arg, buf, sizeof(buf)) ? -EFAULT : 0;
	}
	case ASHMEM_GET_SIZE:
		return i_size_read(file_inode(file));
	case ASHMEM_GET_PROT_MASK:
	case ASHMEM_SET_PROT_MASK:
#if defined(CONFIG_COMPAT) && defined(CONFIG_64BIT)
	case _IOW(0x77, 5, compat_ulong_t):
#endif
		seals = memfd_fcntl(file, F_GET_SEALS, 0);
		if (seals < 0)
			return seals;
		writable = !(seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE));
		if (cmd == ASHMEM_GET_PROT_MASK)
			return PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0);
		if (arg & PROT_WRITE)
			return writable ? 0 : -EINVAL;
		if (!writable)
			return 0;
		return memfd_fcntl(file, F_ADD_SEALS, F_SEAL_FUTURE_WRITE);
	case ASHMEM_GET_FILE_ID:
		return put_user(file_inode(file)->i_ino, (unsigned long __user *)arg);
#if defined(CONFIG_COMPAT) && defined(CONFIG_64BIT)
	case _IOR(0x77, 11, compat_ulong_t):
		return put_user(file_inode(file)->i_ino, (compat_ulong_t __user *)arg);
#endif
	/* Memfd pages are not purgeable. */
	case ASHMEM_PIN:
	case ASHMEM_UNPIN:
		return 0;
	case ASHMEM_GET_PIN_STATUS:
		return 1;
	case ASHMEM_PURGE_ALL_CACHES:
		return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
	default:
		return -ENOTTY;
	}
}
