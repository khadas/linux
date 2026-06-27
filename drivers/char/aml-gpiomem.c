// SPDX-License-Identifier: (GPL-2.0+ OR MIT)
/*
 * Copyright (c) 2026 Khadas Technology Co.,Ltd. All rights reserved.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#define DEVICE_NAME	"aml-gpiomem"
#define DRIVER_NAME	"gpiomem-aml"

struct aml_gpiomem_instance {
	phys_addr_t phys;
	struct cdev cdev;
	dev_t devt;
	char dev_name[32];
};

static struct class *aml_gpiomem_class;

static int aml_gpiomem_open(struct inode *inode, struct file *file)
{
	struct aml_gpiomem_instance *inst;

	inst = container_of(inode->i_cdev, struct aml_gpiomem_instance, cdev);
	file->private_data = inst;

	return 0;
}

static int aml_gpiomem_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct vm_operations_struct aml_gpiomem_vm_ops = {
#ifdef CONFIG_HAVE_IOREMAP_PROT
	.access = generic_access_phys,
#endif
};

static int aml_gpiomem_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct aml_gpiomem_instance *inst = file->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long pfn = inst->phys >> PAGE_SHIFT;

	if (size != PAGE_SIZE)
		return -EINVAL;

	vma->vm_pgoff = pfn;
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vma->vm_ops = &aml_gpiomem_vm_ops;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	return io_remap_pfn_range(vma, vma->vm_start, pfn, PAGE_SIZE,
				  vma->vm_page_prot);
}

static const struct file_operations aml_gpiomem_fops = {
	.owner		= THIS_MODULE,
	.open		= aml_gpiomem_open,
	.release	= aml_gpiomem_release,
	.mmap		= aml_gpiomem_mmap,
};

static int aml_gpiomem_probe(struct platform_device *pdev)
{
	struct aml_gpiomem_instance *inst;
	struct device *dev = &pdev->dev;
	struct device *char_dev;
	struct resource *res;
	const char *name;
	int ret;

	inst = devm_kzalloc(dev, sizeof(*inst), GFP_KERNEL);
	if (!inst)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(dev, -ENOENT, "failed to get IO resource\n");

	if (!PAGE_ALIGNED(res->start) || resource_size(res) < PAGE_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "IO resource must cover one aligned page\n");

	ret = of_property_read_string(dev->of_node, "dev_name", &name);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get device name\n");

	ret = strscpy(inst->dev_name, name, sizeof(inst->dev_name));
	if (ret < 0)
		return dev_err_probe(dev, ret, "device name is too long\n");

	inst->phys = res->start;
	platform_set_drvdata(pdev, inst);

	ret = alloc_chrdev_region(&inst->devt, 0, 1, inst->dev_name);
	if (ret)
		return dev_err_probe(dev, ret, "unable to allocate device number\n");

	cdev_init(&inst->cdev, &aml_gpiomem_fops);
	inst->cdev.owner = THIS_MODULE;

	ret = cdev_add(&inst->cdev, inst->devt, 1);
	if (ret)
		goto err_unregister_chrdev;

	char_dev = device_create(aml_gpiomem_class, dev, inst->devt,
				 inst, "%s", inst->dev_name);
	if (IS_ERR(char_dev)) {
		ret = PTR_ERR(char_dev);
		goto err_cdev_del;
	}

	dev_info(dev, "initialized %s: registers at %pa\n",
		 inst->dev_name, &inst->phys);

	return 0;

err_cdev_del:
	cdev_del(&inst->cdev);
err_unregister_chrdev:
	unregister_chrdev_region(inst->devt, 1);
	return ret;
}

static void aml_gpiomem_remove(struct platform_device *pdev)
{
	struct aml_gpiomem_instance *inst = platform_get_drvdata(pdev);

	device_destroy(aml_gpiomem_class, inst->devt);
	cdev_del(&inst->cdev);
	unregister_chrdev_region(inst->devt, 1);

	dev_info(&pdev->dev, "%s removed\n", inst->dev_name);
}

static const struct of_device_id aml_gpiomem_of_match[] = {
	{ .compatible = "amlogic, gpiomem" },
	{ .compatible = "amlogic,gpiomem" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, aml_gpiomem_of_match);

static struct platform_driver aml_gpiomem_driver = {
	.probe	= aml_gpiomem_probe,
	.remove	= aml_gpiomem_remove,
	.driver	= {
		.name		= DRIVER_NAME,
		.of_match_table	= aml_gpiomem_of_match,
	},
};

static int __init aml_gpiomem_init(void)
{
	int ret;

	aml_gpiomem_class = class_create(DEVICE_NAME);
	if (IS_ERR(aml_gpiomem_class))
		return PTR_ERR(aml_gpiomem_class);

	ret = platform_driver_register(&aml_gpiomem_driver);
	if (ret) {
		class_destroy(aml_gpiomem_class);
		return ret;
	}

	return 0;
}
module_init(aml_gpiomem_init);

static void __exit aml_gpiomem_exit(void)
{
	platform_driver_unregister(&aml_gpiomem_driver);
	class_destroy(aml_gpiomem_class);
}
module_exit(aml_gpiomem_exit);

MODULE_ALIAS("platform:gpiomem-aml");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("gpiomem driver for accessing GPIO from userspace");
MODULE_AUTHOR("Nick Xie <nick@khadas.com>");
