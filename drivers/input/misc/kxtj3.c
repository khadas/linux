// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kionix KXTJ3 tri-axis accelerometer driver
 *
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define KXTJ3_DRV_NAME			"kxtj3"

#define KXTJ3_WHO_AM_I			0x0f
#define KXTJ3_WHO_AM_I_VAL		0x35

#define KXTJ3_XOUT_L			0x06
#define KXTJ3_INT_REL			0x1a
#define KXTJ3_CTRL_REG1			0x1b
#define KXTJ3_INT_CTRL_REG1		0x1e
#define KXTJ3_DATA_CTRL_REG		0x21

#define KXTJ3_PC1_OFF			0x7f
#define KXTJ3_PC1_ON			BIT(7)
#define KXTJ3_DRDYE			BIT(5)

#define KXTJ3_RES_12BIT			BIT(6)

#define KXTJ3_G_2G			0
#define KXTJ3_G_4G			BIT(3)
#define KXTJ3_G_8G			BIT(4)

#define KXTJ3_ODR12_5F			0
#define KXTJ3_ODR25F			1
#define KXTJ3_ODR50F			2
#define KXTJ3_ODR100F			3
#define KXTJ3_ODR200F			4
#define KXTJ3_ODR400F			5
#define KXTJ3_ODR800F			6

#define KXTJ3_INT_CTRL1_DEFAULT		0x34

#define KXTJ3_PRECISION			12
#define KXTJ3_BOUNDARY			BIT(KXTJ3_PRECISION - 1)
#define KXTJ3_RANGE_2G			(2 * 16384)
#define KXTJ3_GSTEP_2G			(KXTJ3_RANGE_2G / KXTJ3_BOUNDARY)

#define KXTJ3_FUZZ			3
#define KXTJ3_FLAT			3
#define KXTJ3_MAX_VAL			32768

#define KXTJ3_DEF_POLL_INTERVAL		100
#define KXTJ3_DEF_MIN_INTERVAL		1
#define KXTJ3_MAX_POLL_INTERVAL		2000

#define GSENSOR_IOCTL_MAGIC		'a'
#define GBUFF_SIZE			12
#define GSENSOR_IOCTL_INIT		_IO(GSENSOR_IOCTL_MAGIC, 0x01)
#define GSENSOR_IOCTL_CLOSE		_IO(GSENSOR_IOCTL_MAGIC, 0x02)
#define GSENSOR_IOCTL_START		_IO(GSENSOR_IOCTL_MAGIC, 0x03)
#define GSENSOR_IOCTL_RESET		_IO(GSENSOR_IOCTL_MAGIC, 0x04)
#define GSENSOR_IOCTL_GETDATA		_IOR(GSENSOR_IOCTL_MAGIC, 0x08, \
						 char[GBUFF_SIZE + 1])
#define GSENSOR_IOCTL_APP_SET_RATE	_IOW(GSENSOR_IOCTL_MAGIC, 0x10, short)
#define GSENSOR_IOCTL_GET_CALIBRATION	_IOR(GSENSOR_IOCTL_MAGIC, 0x11, int[3])

static const struct {
	unsigned int cutoff;
	u8 mask;
} kxtj3_odr_table[] = {
	{ 3,	KXTJ3_ODR800F  },
	{ 5,	KXTJ3_ODR400F  },
	{ 10,	KXTJ3_ODR200F  },
	{ 20,	KXTJ3_ODR100F  },
	{ 40,	KXTJ3_ODR50F   },
	{ 80,	KXTJ3_ODR25F   },
	{ 0,	KXTJ3_ODR12_5F },
};

struct kxtj3_data {
	struct i2c_client *client;
	struct input_dev *input_dev;
	struct miscdevice miscdev;
	unsigned int poll_interval;
	unsigned int min_interval;
	unsigned int active_users;
	unsigned int misc_start_count;
	u8 ctrl_reg1;
	u8 data_ctrl;
	u8 int_ctrl;
	s32 orientation[9];
	struct {
		int x;
		int y;
		int z;
	} axis;
	struct mutex data_lock;
};

static int kxtj3_i2c_read(struct kxtj3_data *tj3, u8 addr, u8 *data, int len)
{
	struct i2c_msg msgs[] = {
		{
			.addr = tj3->client->addr,
			.flags = tj3->client->flags,
			.len = 1,
			.buf = &addr,
		},
		{
			.addr = tj3->client->addr,
			.flags = tj3->client->flags | I2C_M_RD,
			.len = len,
			.buf = data,
		},
	};
	int ret;

	ret = i2c_transfer(tj3->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	return 0;
}

static s16 kxtj3_convert_axis(__le16 raw)
{
	s16 val;

	val = (s16)le16_to_cpu(raw) >> 4;
	val *= KXTJ3_GSTEP_2G;

	return val;
}

static void kxtj3_apply_orientation(struct kxtj3_data *tj3,
				    s16 raw_x, s16 raw_y, s16 raw_z,
				    int *x, int *y, int *z)
{
	*x = tj3->orientation[0] * raw_x +
	     tj3->orientation[1] * raw_y +
	     tj3->orientation[2] * raw_z;
	*y = tj3->orientation[3] * raw_x +
	     tj3->orientation[4] * raw_y +
	     tj3->orientation[5] * raw_z;
	*z = tj3->orientation[6] * raw_x +
	     tj3->orientation[7] * raw_y +
	     tj3->orientation[8] * raw_z;
}

static void kxtj3_report_acceleration_data(struct kxtj3_data *tj3)
{
	__le16 acc_data[3];
	s16 raw_x, raw_y, raw_z;
	int x, y, z;
	int err;

	err = kxtj3_i2c_read(tj3, KXTJ3_XOUT_L, (u8 *)acc_data, sizeof(acc_data));
	if (err < 0) {
		dev_err(&tj3->client->dev, "accelerometer data read failed: %d\n",
			err);
		return;
	}

	raw_x = kxtj3_convert_axis(acc_data[0]);
	raw_y = kxtj3_convert_axis(acc_data[1]);
	raw_z = kxtj3_convert_axis(acc_data[2]);

	kxtj3_apply_orientation(tj3, raw_x, raw_y, raw_z, &x, &y, &z);

	input_report_abs(tj3->input_dev, ABS_X, x);
	input_report_abs(tj3->input_dev, ABS_Y, y);
	input_report_abs(tj3->input_dev, ABS_Z, z);
	input_sync(tj3->input_dev);

	mutex_lock(&tj3->data_lock);
	tj3->axis.x = x;
	tj3->axis.y = y;
	tj3->axis.z = z;
	mutex_unlock(&tj3->data_lock);
}

static irqreturn_t kxtj3_isr(int irq, void *dev)
{
	struct kxtj3_data *tj3 = dev;
	int err;

	kxtj3_report_acceleration_data(tj3);

	err = i2c_smbus_read_byte_data(tj3->client, KXTJ3_INT_REL);
	if (err < 0)
		dev_err(&tj3->client->dev,
			"error clearing interrupt status: %d\n", err);

	return IRQ_HANDLED;
}

static int kxtj3_update_g_range(struct kxtj3_data *tj3, u8 new_g_range)
{
	switch (new_g_range) {
	case KXTJ3_G_2G:
	case KXTJ3_G_4G:
	case KXTJ3_G_8G:
		break;
	default:
		return -EINVAL;
	}

	tj3->ctrl_reg1 &= ~GENMASK(4, 3);
	tj3->ctrl_reg1 |= new_g_range;

	return 0;
}

static int kxtj3_update_odr(struct kxtj3_data *tj3, unsigned int poll_interval)
{
	int err;
	int i;

	for (i = 0; i < ARRAY_SIZE(kxtj3_odr_table); i++) {
		tj3->data_ctrl = kxtj3_odr_table[i].mask;
		if (poll_interval < kxtj3_odr_table[i].cutoff)
			break;
	}

	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_CTRL_REG1, 0);
	if (err < 0)
		return err;

	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_DATA_CTRL_REG,
					tj3->data_ctrl);
	if (err < 0)
		return err;

	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_CTRL_REG1,
					tj3->ctrl_reg1);
	if (err < 0)
		return err;

	return 0;
}

static void kxtj3_device_power_off(struct kxtj3_data *tj3)
{
	int err;

	tj3->ctrl_reg1 &= KXTJ3_PC1_OFF;
	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_CTRL_REG1,
					tj3->ctrl_reg1);
	if (err < 0)
		dev_err(&tj3->client->dev, "soft power off failed: %d\n", err);
}

static int kxtj3_enable(struct kxtj3_data *tj3)
{
	int err;

	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_CTRL_REG1, 0);
	if (err < 0)
		return err;

	if (tj3->client->irq) {
		err = i2c_smbus_write_byte_data(tj3->client,
						KXTJ3_INT_CTRL_REG1,
						tj3->int_ctrl);
		if (err < 0)
			return err;
	}

	err = kxtj3_update_odr(tj3, tj3->poll_interval);
	if (err < 0)
		return err;

	tj3->ctrl_reg1 |= KXTJ3_PC1_ON;
	err = i2c_smbus_write_byte_data(tj3->client, KXTJ3_CTRL_REG1,
					tj3->ctrl_reg1);
	if (err < 0)
		return err;

	if (tj3->client->irq) {
		err = i2c_smbus_read_byte_data(tj3->client, KXTJ3_INT_REL);
		if (err < 0) {
			dev_err(&tj3->client->dev,
				"error clearing interrupt: %d\n", err);
			goto err_poweroff;
		}
	}

	return 0;

err_poweroff:
	kxtj3_device_power_off(tj3);
	return err;
}

static void kxtj3_disable(struct kxtj3_data *tj3)
{
	kxtj3_device_power_off(tj3);
}

static int kxtj3_claim(struct kxtj3_data *tj3)
{
	int err = 0;

	if (!tj3->active_users)
		err = kxtj3_enable(tj3);

	if (err < 0)
		return err;

	tj3->active_users++;

	return 0;
}

static void kxtj3_release(struct kxtj3_data *tj3)
{
	if (!tj3->active_users)
		return;

	tj3->active_users--;
	if (!tj3->active_users)
		kxtj3_disable(tj3);
}

static int kxtj3_input_open(struct input_dev *input)
{
	struct kxtj3_data *tj3 = input_get_drvdata(input);

	return kxtj3_claim(tj3);
}

static void kxtj3_input_close(struct input_dev *input)
{
	struct kxtj3_data *tj3 = input_get_drvdata(input);

	kxtj3_release(tj3);
}

static int kxtj3_misc_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct kxtj3_data *tj3 = container_of(misc, struct kxtj3_data, miscdev);

	file->private_data = tj3;

	return 0;
}

static int kxtj3_misc_release(struct inode *inode, struct file *file)
{
	return 0;
}

static long kxtj3_misc_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct kxtj3_data *tj3 = file->private_data;
	struct input_dev *input_dev = tj3->input_dev;
	void __user *argp = (void __user *)arg;
	short rate;
	int calib[3] = { 0, 0, 0 };
	int axis[3];
	int ret = 0;

	switch (cmd) {
	case GSENSOR_IOCTL_START:
		mutex_lock(&input_dev->mutex);
		ret = kxtj3_claim(tj3);
		if (!ret)
			tj3->misc_start_count++;
		mutex_unlock(&input_dev->mutex);
		break;

	case GSENSOR_IOCTL_CLOSE:
		mutex_lock(&input_dev->mutex);
		if (tj3->misc_start_count) {
			tj3->misc_start_count--;
			kxtj3_release(tj3);
		}
		mutex_unlock(&input_dev->mutex);
		break;

	case GSENSOR_IOCTL_APP_SET_RATE:
		if (copy_from_user(&rate, argp, sizeof(rate)))
			return -EFAULT;

		if (rate < 5)
			rate = 5;
		else if (rate > 200)
			rate = 200;

		mutex_lock(&input_dev->mutex);
		tj3->poll_interval = rate - 2;
		if (tj3->client->irq <= 0)
			input_set_poll_interval(input_dev, tj3->poll_interval);
		if (tj3->active_users)
			ret = kxtj3_update_odr(tj3, tj3->poll_interval);
		mutex_unlock(&input_dev->mutex);
		break;

	case GSENSOR_IOCTL_GETDATA:
		mutex_lock(&input_dev->mutex);
		if (tj3->active_users)
			kxtj3_report_acceleration_data(tj3);
		mutex_unlock(&input_dev->mutex);

		mutex_lock(&tj3->data_lock);
		axis[0] = tj3->axis.x;
		axis[1] = tj3->axis.y;
		axis[2] = tj3->axis.z;
		mutex_unlock(&tj3->data_lock);

		if (copy_to_user(argp, axis, sizeof(axis)))
			return -EFAULT;
		break;

	case GSENSOR_IOCTL_GET_CALIBRATION:
		if (copy_to_user(argp, calib, sizeof(calib)))
			return -EFAULT;
		break;

	case GSENSOR_IOCTL_INIT:
	case GSENSOR_IOCTL_RESET:
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	return ret;
}

static const struct file_operations kxtj3_misc_fops = {
	.owner = THIS_MODULE,
	.open = kxtj3_misc_open,
	.release = kxtj3_misc_release,
	.unlocked_ioctl = kxtj3_misc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = kxtj3_misc_ioctl,
#endif
};

static ssize_t kxtj3_get_poll(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct kxtj3_data *tj3 = i2c_get_clientdata(client);

	return sprintf(buf, "%u\n", tj3->poll_interval);
}

static ssize_t kxtj3_set_poll(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct kxtj3_data *tj3 = i2c_get_clientdata(client);
	struct input_dev *input_dev = tj3->input_dev;
	unsigned int interval;
	int error;

	error = kstrtouint(buf, 10, &interval);
	if (error < 0)
		return error;

	mutex_lock(&input_dev->mutex);

	disable_irq(client->irq);

	tj3->poll_interval = clamp(interval, tj3->min_interval,
				   KXTJ3_MAX_POLL_INTERVAL);
	kxtj3_update_odr(tj3, tj3->poll_interval);

	enable_irq(client->irq);

	mutex_unlock(&input_dev->mutex);

	return count;
}

static DEVICE_ATTR(poll, S_IRUGO | S_IWUSR, kxtj3_get_poll, kxtj3_set_poll);

static struct attribute *kxtj3_attrs[] = {
	&dev_attr_poll.attr,
	NULL
};

static umode_t kxtj3_attr_is_visible(struct kobject *kobj,
				     struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	struct i2c_client *client = to_i2c_client(dev);

	return client->irq ? attr->mode : 0;
}

static const struct attribute_group kxtj3_group = {
	.attrs = kxtj3_attrs,
	.is_visible = kxtj3_attr_is_visible,
};

static const struct attribute_group *kxtj3_groups[] = {
	&kxtj3_group,
	NULL
};

static void kxtj3_poll(struct input_dev *input)
{
	struct kxtj3_data *tj3 = input_get_drvdata(input);
	unsigned int poll_interval = input_get_poll_interval(input);

	kxtj3_report_acceleration_data(tj3);

	if (poll_interval != tj3->poll_interval) {
		kxtj3_update_odr(tj3, poll_interval);
		tj3->poll_interval = poll_interval;
	}
}

static int kxtj3_verify(struct kxtj3_data *tj3)
{
	int ret;

	ret = i2c_smbus_read_byte_data(tj3->client, KXTJ3_WHO_AM_I);
	if (ret < 0) {
		dev_err(&tj3->client->dev, "failed to read chip id: %d\n", ret);
		return ret;
	}

	if (ret != KXTJ3_WHO_AM_I_VAL)
		return -ENODEV;

	return 0;
}

static void kxtj3_misc_deregister(void *data)
{
	struct kxtj3_data *tj3 = data;

	misc_deregister(&tj3->miscdev);
}

static void kxtj3_set_default_orientation(struct kxtj3_data *tj3)
{
	static const s32 identity[9] = {
		1, 0, 0,
		0, 1, 0,
		0, 0, 1,
	};

	memcpy(tj3->orientation, identity, sizeof(identity));
}

static void kxtj3_parse_orientation(struct device *dev, struct kxtj3_data *tj3)
{
	u32 raw[9];
	int ret;
	int i;

	kxtj3_set_default_orientation(tj3);

	ret = device_property_read_u32_array(dev, "kionix,orientation",
					     raw, ARRAY_SIZE(raw));
	if (ret)
		ret = device_property_read_u32_array(dev, "orientation",
						     raw, ARRAY_SIZE(raw));
	if (ret)
		return;

	for (i = 0; i < ARRAY_SIZE(raw); i++)
		tj3->orientation[i] = (s32)raw[i];
}

static u8 kxtj3_parse_g_range(struct device *dev)
{
	u32 range = 2;

	device_property_read_u32(dev, "kionix,g-range", &range);

	switch (range) {
	case 4:
		return KXTJ3_G_4G;
	case 8:
		return KXTJ3_G_8G;
	case 2:
	default:
		return KXTJ3_G_2G;
	}
}

static int kxtj3_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct kxtj3_data *tj3;
	struct input_dev *input_dev;
	u32 poll_interval = 0;
	u32 min_interval = 0;
	int err;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_I2C |
				     I2C_FUNC_SMBUS_BYTE_DATA)) {
		dev_err(dev, "client is not i2c capable\n");
		return -ENXIO;
	}

	tj3 = devm_kzalloc(dev, sizeof(*tj3), GFP_KERNEL);
	if (!tj3)
		return -ENOMEM;

	tj3->client = client;
	tj3->ctrl_reg1 = KXTJ3_RES_12BIT;
	tj3->int_ctrl = KXTJ3_INT_CTRL1_DEFAULT;
	tj3->poll_interval = KXTJ3_DEF_POLL_INTERVAL;
	tj3->min_interval = KXTJ3_DEF_MIN_INTERVAL;
	mutex_init(&tj3->data_lock);
	tj3->axis.x = 0;
	tj3->axis.y = 0;
	tj3->axis.z = 0;

	device_property_read_u32(dev, "poll-interval", &poll_interval);
	if (poll_interval)
		tj3->poll_interval = poll_interval;

	device_property_read_u32(dev, "kionix,min-interval", &min_interval);
	if (min_interval)
		tj3->min_interval = min_interval;

	err = kxtj3_update_g_range(tj3, kxtj3_parse_g_range(dev));
	if (err)
		return err;

	if (client->irq)
		tj3->ctrl_reg1 |= KXTJ3_DRDYE;

	kxtj3_parse_orientation(dev, tj3);

	err = kxtj3_verify(tj3);
	if (err < 0) {
		dev_err(dev, "device not recognized\n");
		return err;
	}

	i2c_set_clientdata(client, tj3);

	input_dev = devm_input_allocate_device(dev);
	if (!input_dev)
		return -ENOMEM;

	input_set_drvdata(input_dev, tj3);
	tj3->input_dev = input_dev;

	input_dev->name = "kxtj3_accel";
	input_dev->id.bustype = BUS_I2C;
	input_dev->open = kxtj3_input_open;
	input_dev->close = kxtj3_input_close;

	input_set_abs_params(input_dev, ABS_X, -KXTJ3_MAX_VAL, KXTJ3_MAX_VAL,
			     KXTJ3_FUZZ, KXTJ3_FLAT);
	input_set_abs_params(input_dev, ABS_Y, -KXTJ3_MAX_VAL, KXTJ3_MAX_VAL,
			     KXTJ3_FUZZ, KXTJ3_FLAT);
	input_set_abs_params(input_dev, ABS_Z, -KXTJ3_MAX_VAL, KXTJ3_MAX_VAL,
			     KXTJ3_FUZZ, KXTJ3_FLAT);

	if (client->irq <= 0) {
		err = input_setup_polling(input_dev, kxtj3_poll);
		if (err)
			return err;

		input_set_poll_interval(input_dev, tj3->poll_interval);
		input_set_min_poll_interval(input_dev, tj3->min_interval);
		input_set_max_poll_interval(input_dev, KXTJ3_MAX_POLL_INTERVAL);
	}

	err = input_register_device(input_dev);
	if (err) {
		dev_err(dev, "unable to register input device %s: %d\n",
			input_dev->name, err);
		return err;
	}

	if (client->irq) {
		err = devm_request_threaded_irq(dev, client->irq, NULL,
						kxtj3_isr,
						IRQF_TRIGGER_RISING |
						IRQF_ONESHOT,
						"kxtj3-irq", tj3);
		if (err) {
			dev_err(dev, "request irq failed: %d\n", err);
			return err;
		}
	}

	tj3->miscdev.minor = MISC_DYNAMIC_MINOR;
	tj3->miscdev.name = "accel";
	tj3->miscdev.fops = &kxtj3_misc_fops;
	tj3->miscdev.parent = dev;

	err = misc_register(&tj3->miscdev);
	if (err) {
		dev_err(dev, "failed to register misc device accel: %d\n", err);
		return err;
	}

	err = devm_add_action_or_reset(dev, kxtj3_misc_deregister, tj3);
	if (err)
		return err;

	return 0;
}

static int kxtj3_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct kxtj3_data *tj3 = i2c_get_clientdata(client);
	struct input_dev *input_dev = tj3->input_dev;

	mutex_lock(&input_dev->mutex);

	if (tj3->active_users)
		kxtj3_disable(tj3);

	mutex_unlock(&input_dev->mutex);

	return 0;
}

static int kxtj3_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct kxtj3_data *tj3 = i2c_get_clientdata(client);
	struct input_dev *input_dev = tj3->input_dev;

	mutex_lock(&input_dev->mutex);

	if (tj3->active_users)
		kxtj3_enable(tj3);

	mutex_unlock(&input_dev->mutex);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(kxtj3_pm_ops, kxtj3_suspend, kxtj3_resume);

static const struct of_device_id kxtj3_of_match[] = {
	{ .compatible = "kionix,kxtj3" },
	{ }
};
MODULE_DEVICE_TABLE(of, kxtj3_of_match);

static const struct i2c_device_id kxtj3_id[] = {
	{ KXTJ3_DRV_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, kxtj3_id);

static struct i2c_driver kxtj3_driver = {
	.driver = {
		.name = KXTJ3_DRV_NAME,
		.of_match_table = kxtj3_of_match,
		.dev_groups = kxtj3_groups,
		.pm = pm_sleep_ptr(&kxtj3_pm_ops),
	},
	.probe = kxtj3_probe,
	.id_table = kxtj3_id,
};

module_i2c_driver(kxtj3_driver);

MODULE_AUTHOR("Nick <nick@khadas.com>");
MODULE_DESCRIPTION("Kionix KXTJ3 accelerometer driver");
MODULE_LICENSE("GPL");
