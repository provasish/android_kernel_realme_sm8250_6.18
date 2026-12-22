// SPDX-License-Identifier: GPL-2.0
/*
 * m0: a small C ashmem for kernels built without Rust.
 *
 * The 6.18 ACK ships ashmem only as a Rust driver (CONFIG_ASHMEM depends on
 * RUST). Android's libcutils still needs /dev/ashmem, and, with memfd mode
 * on, the ashmem ioctls on memfds (mm/shmem.c calls ashmem_memfd_ioctl()).
 *
 * This keeps the user ABI of drivers/staging/android/uapi/ashmem.h: names,
 * sizes, prot masks, file ids. Unpinned ranges are never purged (PIN always
 * answers ASHMEM_NOT_PURGED), so there is no shrinker.
 */

#include <linux/compat.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/memfd.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/personality.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "ashmem.h"

#define PROT_MASK	(PROT_EXEC | PROT_READ | PROT_WRITE)

struct ashmem_area {
	struct mutex lock;
	char name[ASHMEM_FULL_NAME_LEN];	/* "dev/ashmem/" + user name */
	struct file *file;			/* shmem backing, set at first mmap */
	size_t size;
	unsigned long prot_mask;
};

static int ashmem_open(struct inode *inode, struct file *file)
{
	struct ashmem_area *asma;
	int ret;

	ret = generic_file_open(inode, file);
	if (ret)
		return ret;
	asma = kzalloc(sizeof(*asma), GFP_KERNEL);
	if (!asma)
		return -ENOMEM;
	mutex_init(&asma->lock);
	memcpy(asma->name, ASHMEM_NAME_PREFIX, ASHMEM_NAME_PREFIX_LEN);
	asma->prot_mask = PROT_MASK;
	file->private_data = asma;
	return 0;
}

static int ashmem_release(struct inode *inode, struct file *file)
{
	struct ashmem_area *asma = file->private_data;

	if (asma->file)
		fput(asma->file);
	kfree(asma);
	return 0;
}

static unsigned long may_flags(unsigned long prot)
{
	return _calc_vm_trans(prot, PROT_READ, VM_MAYREAD) |
	       _calc_vm_trans(prot, PROT_WRITE, VM_MAYWRITE) |
	       _calc_vm_trans(prot, PROT_EXEC, VM_MAYEXEC);
}

static int ashmem_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ashmem_area *asma = file->private_data;
	unsigned long prot_mask;
	struct file *vmfile;
	int ret = 0;

	mutex_lock(&asma->lock);
	if (!asma->size) {
		ret = -EINVAL;
		goto out;
	}
	if (vma->vm_end - vma->vm_start > PAGE_ALIGN(asma->size)) {
		ret = -EINVAL;
		goto out;
	}
	prot_mask = asma->prot_mask;
	if ((vma->vm_flags & ~calc_vm_prot_bits(prot_mask, 0)) &
	    calc_vm_prot_bits(PROT_MASK, 0)) {
		ret = -EPERM;
		goto out;
	}
	vm_flags_clear(vma, may_flags(~prot_mask & PROT_MASK));

	if (!asma->file) {
		const char *name = asma->name[ASHMEM_NAME_PREFIX_LEN] ?
				   asma->name : ASHMEM_NAME_DEF;

		vmfile = shmem_file_setup(name, asma->size, VM_NORESERVE);
		if (IS_ERR(vmfile)) {
			ret = PTR_ERR(vmfile);
			goto out;
		}
		vmfile->f_mode |= FMODE_LSEEK;
		asma->file = vmfile;
	}
	vmfile = asma->file;
	vma_set_file(vma, vmfile);
	ret = vmfile->f_op->mmap(vmfile, vma);
out:
	mutex_unlock(&asma->lock);
	return ret;
}

static long set_prot_mask(struct ashmem_area *asma, unsigned long prot)
{
	long ret = 0;

	mutex_lock(&asma->lock);
	if ((asma->prot_mask & prot) != prot) {
		ret = -EINVAL;	/* masks only ever shrink */
		goto out;
	}
	if ((current->personality & READ_IMPLIES_EXEC) && (prot & PROT_READ))
		prot |= PROT_EXEC;
	asma->prot_mask = prot;
out:
	mutex_unlock(&asma->lock);
	return ret;
}

static long ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ashmem_area *asma = file->private_data;
	char name[ASHMEM_NAME_LEN];
	long ret = -ENOTTY;
	size_t len;

	switch (cmd) {
	case ASHMEM_SET_NAME:
		if (strncpy_from_user(name, (void __user *)arg, sizeof(name)) < 0)
			return -EFAULT;
		name[ASHMEM_NAME_LEN - 1] = 0;
		mutex_lock(&asma->lock);
		if (asma->file) {
			ret = -EINVAL;
		} else {
			strscpy(asma->name + ASHMEM_NAME_PREFIX_LEN, name,
				ASHMEM_NAME_LEN);
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_GET_NAME:
		mutex_lock(&asma->lock);
		if (asma->name[ASHMEM_NAME_PREFIX_LEN])
			strscpy(name, asma->name + ASHMEM_NAME_PREFIX_LEN,
				sizeof(name));
		else
			strscpy(name, ASHMEM_NAME_DEF, sizeof(name));
		mutex_unlock(&asma->lock);
		len = strlen(name) + 1;
		ret = copy_to_user((void __user *)arg, name, len) ? -EFAULT : 0;
		break;
	case ASHMEM_SET_SIZE:
		mutex_lock(&asma->lock);
		if (asma->file) {
			ret = -EINVAL;
		} else {
			asma->size = (size_t)arg;
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_GET_SIZE:
		ret = asma->size;
		break;
	case ASHMEM_SET_PROT_MASK:
		ret = set_prot_mask(asma, arg);
		break;
	case ASHMEM_GET_PROT_MASK:
		ret = asma->prot_mask;
		break;
	case ASHMEM_PIN:
		ret = ASHMEM_NOT_PURGED;	/* nothing is ever purged */
		break;
	case ASHMEM_UNPIN:
		ret = 0;
		break;
	case ASHMEM_GET_PIN_STATUS:
		ret = ASHMEM_IS_PINNED;
		break;
	case ASHMEM_PURGE_ALL_CACHES:
		ret = capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
		break;
	case ASHMEM_GET_FILE_ID: {
		unsigned long ino;

		mutex_lock(&asma->lock);
		ino = file_inode(asma->file ? asma->file : file)->i_ino;
		mutex_unlock(&asma->lock);
		ret = copy_to_user((void __user *)arg, &ino, sizeof(ino)) ?
		      -EFAULT : 0;
		break;
	}
	}
	return ret;
}

#ifdef CONFIG_COMPAT
static long ashmem_compat_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	switch (cmd) {
	case COMPAT_ASHMEM_SET_SIZE:
		cmd = ASHMEM_SET_SIZE;
		break;
	case COMPAT_ASHMEM_SET_PROT_MASK:
		cmd = ASHMEM_SET_PROT_MASK;
		break;
	case COMPAT_ASHMEM_GET_FILE_ID: {
		struct ashmem_area *asma = file->private_data;
		u32 ino;

		mutex_lock(&asma->lock);
		ino = file_inode(asma->file ? asma->file : file)->i_ino;
		mutex_unlock(&asma->lock);
		return put_user(ino, (u32 __user *)compat_ptr(arg));
	}
	default:
		arg = (unsigned long)compat_ptr(arg);
		break;
	}
	return ashmem_ioctl(file, cmd, arg);
}
#endif

static const struct file_operations ashmem_fops = {
	.owner = THIS_MODULE,
	.open = ashmem_open,
	.release = ashmem_release,
	.mmap = ashmem_mmap,
	.unlocked_ioctl = ashmem_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ashmem_compat_ioctl,
#endif
};

static struct miscdevice ashmem_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ashmem",
	.fops = &ashmem_fops,
};

/* ashmem ioctls on memfds, called from mm/shmem.c for SHMEM_FL_MEMFD files */
long ashmem_memfd_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	const long write_seals = F_SEAL_WRITE | F_SEAL_FUTURE_WRITE;
	struct name_snapshot snap;
	char name[ASHMEM_NAME_LEN];
	const char *n;
	long seals;

#ifdef CONFIG_COMPAT
	if (in_compat_syscall()) {
		switch (cmd) {
		case COMPAT_ASHMEM_SET_SIZE:
			cmd = ASHMEM_SET_SIZE;
			break;
		case COMPAT_ASHMEM_SET_PROT_MASK:
			cmd = ASHMEM_SET_PROT_MASK;
			break;
		case COMPAT_ASHMEM_GET_FILE_ID:
			return put_user((u32)file_inode(file)->i_ino,
					(u32 __user *)compat_ptr(arg));
		default:
			arg = (unsigned long)compat_ptr(arg);
			break;
		}
	}
#endif
	switch (cmd) {
	case ASHMEM_GET_NAME:
		take_dentry_name_snapshot(&snap, file->f_path.dentry);
		n = snap.name.name;
		if (!strncmp(n, "memfd:", 6))
			n += 6;
		strscpy(name, n, sizeof(name));
		release_dentry_name_snapshot(&snap);
		return copy_to_user((void __user *)arg, name, strlen(name) + 1) ?
		       -EFAULT : 0;
	case ASHMEM_GET_SIZE:
		return i_size_read(file_inode(file));
	case ASHMEM_SET_PROT_MASK:
		seals = memfd_fcntl(file, F_GET_SEALS, 0);
		if (seals < 0)
			return seals;
		arg |= PROT_READ | PROT_EXEC;
		if ((seals & write_seals) && (arg & PROT_WRITE))
			return -EINVAL;
		if (!(seals & write_seals) && !(arg & PROT_WRITE)) {
			seals = memfd_fcntl(file, F_ADD_SEALS, F_SEAL_FUTURE_WRITE);
			if (seals < 0)
				return seals;
		}
		return 0;
	case ASHMEM_GET_PROT_MASK:
		seals = memfd_fcntl(file, F_GET_SEALS, 0);
		if (seals < 0)
			return seals;
		return (seals & write_seals) ? PROT_READ | PROT_EXEC : PROT_MASK;
	case ASHMEM_PIN:
		return ASHMEM_NOT_PURGED;
	case ASHMEM_UNPIN:
		return 0;
	case ASHMEM_GET_PIN_STATUS:
		return ASHMEM_IS_PINNED;
	case ASHMEM_GET_FILE_ID: {
		unsigned long ino = file_inode(file)->i_ino;

		return copy_to_user((void __user *)arg, &ino, sizeof(ino)) ?
		       -EFAULT : 0;
	}
	}
	return -ENOTTY;
}

static int __init ashmem_c_init(void)
{
	int ret = misc_register(&ashmem_misc);

	if (ret)
		pr_err("ashmem: misc_register: %d\n", ret);
	else
		pr_info("ashmem: C driver (no purging), /dev/ashmem\n");
	return ret;
}
device_initcall(ashmem_c_init);
