// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017 Linaro Ltd.
 */

#include <dt-bindings/firmware/qcom,scm.h>
#include <linux/kernel.h>
#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/firmware/qcom/qcom_scm.h>

#define QCOM_RMTFS_MEM_DEV_MAX	(MINORMASK + 1)
#define NUM_MAX_VMIDS		2

static dev_t qcom_rmtfs_mem_major;
/*
 * The fixed Sony pool is provisioned after userspace starts, while MPSS is
 * offline. Keep firmware ownership changes out of the initial probe.
 */
static bool stock_memshare_enable;
/* The fixed device's probe and remove are serialized by its device lock. */
static bool stock_memshare_tainted;

module_param(stock_memshare_enable, bool, 0600);
MODULE_PARM_DESC(stock_memshare_enable, "Allow provisioning the fixed Sony modem pool");

/* Boundaries of the overlapping EFS mapping used before kexec. */
static const struct {
	phys_addr_t addr;
	size_t size;
} stock_memshare_segments[] = {
	{ 0xefc00000, SZ_2M },
	{ 0xefe00000, SZ_2M },
	{ 0xf0000000, SZ_1M },
};

struct qcom_rmtfs_mem {
	struct device dev;
	struct cdev cdev;

	void *base;
	phys_addr_t addr;
	phys_addr_t size;

	unsigned int client_id;
	bool remote_only;
	unsigned int stock_segments;

	u64 perms;
};

static ssize_t qcom_rmtfs_mem_show(struct device *dev,
			      struct device_attribute *attr,
			      char *buf);

static DEVICE_ATTR(phys_addr, 0444, qcom_rmtfs_mem_show, NULL);
static DEVICE_ATTR(size, 0444, qcom_rmtfs_mem_show, NULL);
static DEVICE_ATTR(client_id, 0444, qcom_rmtfs_mem_show, NULL);

static ssize_t qcom_rmtfs_mem_show(struct device *dev,
			      struct device_attribute *attr,
			      char *buf)
{
	struct qcom_rmtfs_mem *rmtfs_mem = container_of(dev,
							struct qcom_rmtfs_mem,
							dev);

	if (attr == &dev_attr_phys_addr)
		return sprintf(buf, "%pa\n", &rmtfs_mem->addr);
	if (attr == &dev_attr_size)
		return sprintf(buf, "%pa\n", &rmtfs_mem->size);
	if (attr == &dev_attr_client_id)
		return sprintf(buf, "%d\n", rmtfs_mem->client_id);

	return -EINVAL;
}

static struct attribute *qcom_rmtfs_mem_attrs[] = {
	&dev_attr_phys_addr.attr,
	&dev_attr_size.attr,
	&dev_attr_client_id.attr,
	NULL
};
ATTRIBUTE_GROUPS(qcom_rmtfs_mem);

static int qcom_rmtfs_mem_open(struct inode *inode, struct file *filp)
{
	struct qcom_rmtfs_mem *rmtfs_mem = container_of(inode->i_cdev,
							struct qcom_rmtfs_mem,
							cdev);

	get_device(&rmtfs_mem->dev);
	filp->private_data = rmtfs_mem;

	return 0;
}
static ssize_t qcom_rmtfs_mem_read(struct file *filp,
			      char __user *buf, size_t count, loff_t *f_pos)
{
	struct qcom_rmtfs_mem *rmtfs_mem = filp->private_data;

	if (*f_pos >= rmtfs_mem->size)
		return 0;

	if (*f_pos + count >= rmtfs_mem->size)
		count = rmtfs_mem->size - *f_pos;

	if (copy_to_user(buf, rmtfs_mem->base + *f_pos, count))
		return -EFAULT;

	*f_pos += count;
	return count;
}

static ssize_t qcom_rmtfs_mem_write(struct file *filp,
			       const char __user *buf, size_t count,
			       loff_t *f_pos)
{
	struct qcom_rmtfs_mem *rmtfs_mem = filp->private_data;

	if (*f_pos >= rmtfs_mem->size)
		return 0;

	if (*f_pos + count >= rmtfs_mem->size)
		count = rmtfs_mem->size - *f_pos;

	if (copy_from_user(rmtfs_mem->base + *f_pos, buf, count))
		return -EFAULT;

	*f_pos += count;
	return count;
}

static int qcom_rmtfs_mem_release(struct inode *inode, struct file *filp)
{
	struct qcom_rmtfs_mem *rmtfs_mem = filp->private_data;

	put_device(&rmtfs_mem->dev);

	return 0;
}

static const struct class rmtfs_class = {
	.name           = "rmtfs",
};

static int qcom_rmtfs_mem_mmap(struct file *filep, struct vm_area_struct *vma)
{
	struct qcom_rmtfs_mem *rmtfs_mem = filep->private_data;

	if (vma->vm_end - vma->vm_start > rmtfs_mem->size) {
		dev_dbg(&rmtfs_mem->dev,
			"vm_end[%lu] - vm_start[%lu] [%lu] > mem->size[%pa]\n",
			vma->vm_end, vma->vm_start,
			(vma->vm_end - vma->vm_start), &rmtfs_mem->size);
		return -EINVAL;
	}

	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	return remap_pfn_range(vma,
			       vma->vm_start,
			       rmtfs_mem->addr >> PAGE_SHIFT,
			       vma->vm_end - vma->vm_start,
			       vma->vm_page_prot);
}

static const struct file_operations qcom_rmtfs_mem_fops = {
	.owner = THIS_MODULE,
	.open = qcom_rmtfs_mem_open,
	.read = qcom_rmtfs_mem_read,
	.write = qcom_rmtfs_mem_write,
	.release = qcom_rmtfs_mem_release,
	.llseek = default_llseek,
	.mmap = qcom_rmtfs_mem_mmap,
};

static void qcom_rmtfs_mem_release_device(struct device *dev)
{
	struct qcom_rmtfs_mem *rmtfs_mem = container_of(dev,
							struct qcom_rmtfs_mem,
							dev);

	kfree(rmtfs_mem);
}

static int qcom_rmtfs_mem_reclaim(struct qcom_rmtfs_mem *region)
{
	struct qcom_scm_vmperm owner = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RW,
	};

	int first_error = 0;

	if (!region->stock_segments)
		return qcom_scm_assign_mem(region->addr, region->size, &region->perms,
					   &owner, 1);

	while (region->stock_segments) {
		unsigned int index = --region->stock_segments;
		u64 source_vm = BIT_ULL(QCOM_SCM_VMID_MSS_MSA);
		int ret;

		ret = qcom_scm_assign_mem(stock_memshare_segments[index].addr,
					  stock_memshare_segments[index].size,
					  &source_vm, &owner, 1);
		if (ret && !first_error)
			first_error = ret;
	}
	if (first_error)
		stock_memshare_tainted = true;

	return first_error;
}

static int qcom_rmtfs_assign_stock_segments(struct platform_device *pdev,
					   struct qcom_rmtfs_mem *region,
					   const struct qcom_scm_vmperm *owner)
{
	unsigned int index;

	for (index = 0; index < ARRAY_SIZE(stock_memshare_segments); index++) {
		phys_addr_t addr = stock_memshare_segments[index].addr;
		phys_addr_t size = stock_memshare_segments[index].size;
		u64 source_vm = BIT_ULL(QCOM_SCM_VMID_HLOS);
		int ret;

		msleep(250);
		ret = qcom_scm_assign_mem(addr, size, &source_vm, owner, 1);
		if (ret) {
			dev_err(&pdev->dev, "cannot assign modem memory segment %u: %d\n",
				index + 1, ret);
			stock_memshare_tainted = true;
			if (region->stock_segments && qcom_rmtfs_mem_reclaim(region))
				dev_err(&pdev->dev, "failed to reclaim split memshare\n");
			return ret;
		}

		region->stock_segments++;
	}
	region->perms = BIT_ULL(QCOM_SCM_VMID_MSS_MSA);
	return 0;
}

static int qcom_rmtfs_mem_publish_remote_only(struct platform_device *pdev,
					     struct qcom_rmtfs_mem *region)
{
	struct device_node *node = pdev->dev.of_node;
	struct qcom_scm_vmperm owner = {
		.vmid = QCOM_SCM_VMID_MSS_MSA,
		.perm = QCOM_SCM_PERM_RW,
	};
	bool stock_pool = region->addr == 0xefc00000;
	void *mapping;
	u32 vmid;
	int ret;

	if (region->client_id != 2 || region->size != SZ_4M + SZ_1M ||
	    !IS_ALIGNED(region->addr, SZ_2M) ||
	    of_property_count_u32_elems(node, "qcom,vmid") != 1 ||
	    of_property_read_u32(node, "qcom,vmid", &vmid) ||
	    vmid != owner.vmid)
		return -EINVAL;

	if (stock_pool && !READ_ONCE(stock_memshare_enable))
		return -ENODEV;
	if (stock_pool && stock_memshare_tainted)
		return -EIO;
	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	mapping = memremap(region->addr, region->size, MEMREMAP_WC);
	if (!mapping)
		return -ENOMEM;
	memset(mapping, 0, region->size);
	wmb();
	if (stock_pool && memchr_inv(mapping, 0, region->size)) {
		memunmap(mapping);
		return -EIO;
	}
	memunmap(mapping);

	if (stock_pool) {
		ret = qcom_rmtfs_assign_stock_segments(pdev, region, &owner);
	} else {
		region->perms = BIT_ULL(QCOM_SCM_VMID_HLOS);
		ret = qcom_scm_assign_mem(region->addr, region->size, &region->perms,
					  &owner, 1);
	}
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "assign modem-only memory failed\n");

	/* Publish the address and size without creating a CPU-accessible char device. */
	ret = device_add(&region->dev);
	if (ret) {
		int reclaim = qcom_rmtfs_mem_reclaim(region);

		if (reclaim)
			dev_err(&pdev->dev, "failed to reclaim modem-only memory: %d\n",
				reclaim);
		return ret;
	}

	dev_set_drvdata(&pdev->dev, region);
	dev_info(&pdev->dev, "assigned %pa bytes to modem only at %pa\n",
		 &region->size, &region->addr);
	return 0;
}

static int qcom_rmtfs_mem_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct qcom_scm_vmperm perms[NUM_MAX_VMIDS + 1];
	struct reserved_mem *rmem;
	struct qcom_rmtfs_mem *rmtfs_mem;
	u32 client_id;
	u32 vmid[NUM_MAX_VMIDS];
	int num_vmids;
	int ret, i;

	rmem = of_reserved_mem_lookup(node);
	if (!rmem) {
		dev_err(&pdev->dev, "failed to acquire memory region\n");
		return -EINVAL;
	}

	ret = of_property_read_u32(node, "qcom,client-id", &client_id);
	if (ret) {
		dev_err(&pdev->dev, "failed to parse \"qcom,client-id\"\n");
		return ret;

	}

	rmtfs_mem = kzalloc(sizeof(*rmtfs_mem), GFP_KERNEL);
	if (!rmtfs_mem)
		return -ENOMEM;

	rmtfs_mem->addr = rmem->base;
	rmtfs_mem->client_id = client_id;
	rmtfs_mem->size = rmem->size;
	rmtfs_mem->remote_only = of_property_read_bool(node, "sony,memshare-remote-only");

	/*
	 * If requested, discard the first and last 4k block in order to ensure
	 * that the rmtfs region isn't adjacent to other protected regions.
	 */
	if (of_property_read_bool(node, "qcom,use-guard-pages")) {
		rmtfs_mem->addr += SZ_4K;
		rmtfs_mem->size -= 2 * SZ_4K;
	}

	device_initialize(&rmtfs_mem->dev);
	rmtfs_mem->dev.parent = &pdev->dev;
	rmtfs_mem->dev.groups = qcom_rmtfs_mem_groups;
	rmtfs_mem->dev.release = qcom_rmtfs_mem_release_device;

	ret = dev_set_name(&rmtfs_mem->dev, "qcom_rmtfs_mem%d", client_id);
	if (ret)
		goto put_device;
	rmtfs_mem->dev.id = client_id;
	rmtfs_mem->dev.class = &rmtfs_class;

	if (rmtfs_mem->remote_only) {
		ret = qcom_rmtfs_mem_publish_remote_only(pdev, rmtfs_mem);
		if (ret)
			goto put_device;
		return 0;
	}

	rmtfs_mem->base = devm_memremap(&rmtfs_mem->dev, rmtfs_mem->addr,
					rmtfs_mem->size, MEMREMAP_WC);
	if (IS_ERR(rmtfs_mem->base)) {
		dev_err(&pdev->dev, "failed to remap rmtfs_mem region\n");
		ret = PTR_ERR(rmtfs_mem->base);
		goto put_device;
	}

	cdev_init(&rmtfs_mem->cdev, &qcom_rmtfs_mem_fops);
	rmtfs_mem->cdev.owner = THIS_MODULE;

	rmtfs_mem->dev.devt = MKDEV(MAJOR(qcom_rmtfs_mem_major), client_id);

	ret = cdev_device_add(&rmtfs_mem->cdev, &rmtfs_mem->dev);
	if (ret) {
		dev_err(&pdev->dev, "failed to add cdev: %d\n", ret);
		goto put_device;
	}

	num_vmids = of_property_count_u32_elems(node, "qcom,vmid");
	if (num_vmids == -EINVAL) {
		/* qcom,vmid is optional */
		num_vmids = 0;
	} else if (num_vmids < 0) {
		dev_err(&pdev->dev, "failed to count qcom,vmid elements: %d\n", num_vmids);
		ret = num_vmids;
		goto remove_cdev;
	} else if (num_vmids > NUM_MAX_VMIDS) {
		dev_warn(&pdev->dev,
			 "too many VMIDs (%d) specified! Only mapping first %d entries\n",
			 num_vmids, NUM_MAX_VMIDS);
		num_vmids = NUM_MAX_VMIDS;
	}

	ret = of_property_read_u32_array(node, "qcom,vmid", vmid, num_vmids);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(&pdev->dev, "failed to parse qcom,vmid\n");
		goto remove_cdev;
	} else if (!ret) {
		if (!qcom_scm_is_available()) {
			ret = -EPROBE_DEFER;
			goto remove_cdev;
		}

		perms[0].vmid = QCOM_SCM_VMID_HLOS;
		perms[0].perm = QCOM_SCM_PERM_RW;

		for (i = 0; i < num_vmids; i++) {
			perms[i + 1].vmid = vmid[i];
			perms[i + 1].perm = QCOM_SCM_PERM_RW;
		}

		rmtfs_mem->perms = BIT(QCOM_SCM_VMID_HLOS);
		ret = qcom_scm_assign_mem(rmtfs_mem->addr, rmtfs_mem->size,
					  &rmtfs_mem->perms, perms, num_vmids + 1);
		if (ret < 0) {
			dev_err(&pdev->dev, "assign memory failed\n");
			goto remove_cdev;
		}
	}

	dev_set_drvdata(&pdev->dev, rmtfs_mem);

	return 0;

remove_cdev:
	cdev_device_del(&rmtfs_mem->cdev, &rmtfs_mem->dev);
put_device:
	put_device(&rmtfs_mem->dev);

	return ret;
}

static void qcom_rmtfs_mem_remove(struct platform_device *pdev)
{
	struct qcom_rmtfs_mem *rmtfs_mem = dev_get_drvdata(&pdev->dev);
	int ret;

	if (rmtfs_mem->perms) {
		ret = qcom_rmtfs_mem_reclaim(rmtfs_mem);
		if (ret)
			dev_err(&pdev->dev, "failed to reclaim shared memory: %d\n", ret);
	}

	if (rmtfs_mem->remote_only)
		device_del(&rmtfs_mem->dev);
	else
		cdev_device_del(&rmtfs_mem->cdev, &rmtfs_mem->dev);
	put_device(&rmtfs_mem->dev);
}

static const struct of_device_id qcom_rmtfs_mem_of_match[] = {
	{ .compatible = "qcom,rmtfs-mem" },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_rmtfs_mem_of_match);

static struct platform_driver qcom_rmtfs_mem_driver = {
	.probe = qcom_rmtfs_mem_probe,
	.remove = qcom_rmtfs_mem_remove,
	.driver  = {
		.name  = "qcom_rmtfs_mem",
		.of_match_table = qcom_rmtfs_mem_of_match,
	},
};

static int __init qcom_rmtfs_mem_init(void)
{
	int ret;

	ret = class_register(&rmtfs_class);
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&qcom_rmtfs_mem_major, 0,
				  QCOM_RMTFS_MEM_DEV_MAX, "qcom_rmtfs_mem");
	if (ret < 0) {
		pr_err("qcom_rmtfs_mem: failed to allocate char dev region\n");
		goto unregister_class;
	}

	ret = platform_driver_register(&qcom_rmtfs_mem_driver);
	if (ret < 0) {
		pr_err("qcom_rmtfs_mem: failed to register rmtfs_mem driver\n");
		goto unregister_chrdev;
	}

	return 0;

unregister_chrdev:
	unregister_chrdev_region(qcom_rmtfs_mem_major, QCOM_RMTFS_MEM_DEV_MAX);
unregister_class:
	class_unregister(&rmtfs_class);
	return ret;
}
module_init(qcom_rmtfs_mem_init);

static void __exit qcom_rmtfs_mem_exit(void)
{
	platform_driver_unregister(&qcom_rmtfs_mem_driver);
	unregister_chrdev_region(qcom_rmtfs_mem_major, QCOM_RMTFS_MEM_DEV_MAX);
	class_unregister(&rmtfs_class);
}
module_exit(qcom_rmtfs_mem_exit);

MODULE_AUTHOR("Linaro Ltd");
MODULE_DESCRIPTION("Qualcomm Remote Filesystem memory driver");
MODULE_LICENSE("GPL v2");
